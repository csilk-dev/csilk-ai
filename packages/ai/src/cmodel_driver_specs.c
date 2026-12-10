/**
 * @file cmodel_driver_specs.c
 * @brief Per-protocol driver specs, vtable instances, init functions, and
 *        registration for the cmodel-backed AI drivers.
 *
 * Extracted from cmodel_driver.c. Each protocol's spec struct encodes its
 * defaults and flags; the shared chat/embeddings/free implementations live
 * in cmodel_driver.c.
 * @copyright MIT License
 */

#include "cmodel_driver_internal.h"
#include "ai_internal.h"
#include "csilk/drivers/ai.h"

#include <stdbool.h>
#include <stddef.h>

/* ── per-protocol specs ───────────────────────────────────────────────── */

static const cmodel_driver_spec_t s_spec_openai = {
    .name = "openai",
    .protocol = CM_PROTOCOL_OPENAI_CHAT,
    .default_base_url = "https://api.openai.com/v1",
    .default_model = "gpt-3.5-turbo",
    .options_ns = "openai",
    .require_api_key = true,
    .require_non_empty_key = false,
    .supports_embeddings = true,
};

static const cmodel_driver_spec_t s_spec_openai_responses = {
    .name = "openai_responses",
    .protocol = CM_PROTOCOL_OPENAI_RESPONSES,
    .default_base_url = "https://api.openai.com/v1",
    .default_model = "gpt-4o",
    .options_ns = "openai_responses",
    .require_api_key = true,
    .require_non_empty_key = true,
    .supports_embeddings = false,
};

static const cmodel_driver_spec_t s_spec_anthropic = {
    .name = "anthropic",
    .protocol = CM_PROTOCOL_ANTHROPIC,
    .default_base_url = "https://api.anthropic.com/v1",
    .default_model = "claude-3-5-sonnet-20241022",
    .options_ns = "anthropic",
    .require_api_key = true,
    .require_non_empty_key = true,
    .supports_embeddings = false,
};

static const cmodel_driver_spec_t s_spec_ollama = {
    .name = "ollama",
    .protocol = CM_PROTOCOL_OLLAMA,
    .default_base_url = "http://localhost:11434",
    .default_model = "llama3",
    .options_ns = "ollama",
    .require_api_key = false,
    .require_non_empty_key = false,
    .supports_embeddings = true,
};

static const cmodel_driver_spec_t s_spec_gemini = {
    .name = "gemini",
    .protocol = CM_PROTOCOL_GEMINI,
    .default_base_url = "https://generativelanguage.googleapis.com",
    .default_model = "gemini-2.0-flash",
    .options_ns = "gemini",
    .require_api_key = true,
    .require_non_empty_key = true,
    .supports_embeddings = true,
};

static const cmodel_driver_spec_t s_spec_dashscope = {
    .name = "dashscope",
    .protocol = CM_PROTOCOL_DASHSCOPE,
    .default_base_url = "https://dashscope.aliyuncs.com",
    .default_model = "qwen-plus",
    .options_ns = "dashscope",
    .require_api_key = true,
    .require_non_empty_key = true,
    .supports_embeddings = true,
};

/* ── per-protocol init wrappers ───────────────────────────────────────── */

static void*
cmodel_init_openai(const char* api_key, const char* base_url)
{
    return cmodel_driver_init_with_spec(&s_spec_openai, api_key, base_url);
}

static void*
cmodel_init_openai_responses(const char* api_key, const char* base_url)
{
    return cmodel_driver_init_with_spec(&s_spec_openai_responses, api_key, base_url);
}

static void*
cmodel_init_anthropic(const char* api_key, const char* base_url)
{
    return cmodel_driver_init_with_spec(&s_spec_anthropic, api_key, base_url);
}

static void*
cmodel_init_ollama(const char* api_key, const char* base_url)
{
    return cmodel_driver_init_with_spec(&s_spec_ollama, api_key, base_url);
}

static void*
cmodel_init_gemini(const char* api_key, const char* base_url)
{
    return cmodel_driver_init_with_spec(&s_spec_gemini, api_key, base_url);
}

static void*
cmodel_init_dashscope(const char* api_key, const char* base_url)
{
    return cmodel_driver_init_with_spec(&s_spec_dashscope, api_key, base_url);
}

/* ── driver vtable instances ──────────────────────────────────────────── */

static const csilk_ai_driver_t s_driver_openai = {
    .name = "openai",
    .init = cmodel_init_openai,
    .chat = cmodel_driver_chat,
    .embeddings = cmodel_driver_embeddings,
    .free = cmodel_driver_free,
};

static const csilk_ai_driver_t s_driver_openai_responses = {
    .name = "openai_responses",
    .init = cmodel_init_openai_responses,
    .chat = cmodel_driver_chat,
    .embeddings = nullptr,
    .free = cmodel_driver_free,
};

static const csilk_ai_driver_t s_driver_anthropic = {
    .name = "anthropic",
    .init = cmodel_init_anthropic,
    .chat = cmodel_driver_chat,
    .embeddings = nullptr,
    .free = cmodel_driver_free,
};

static const csilk_ai_driver_t s_driver_claude = {
    .name = "claude",
    .init = cmodel_init_anthropic,
    .chat = cmodel_driver_chat,
    .embeddings = nullptr,
    .free = cmodel_driver_free,
};

static const csilk_ai_driver_t s_driver_ollama = {
    .name = "ollama",
    .init = cmodel_init_ollama,
    .chat = cmodel_driver_chat,
    .embeddings = cmodel_driver_embeddings,
    .free = cmodel_driver_free,
};

static const csilk_ai_driver_t s_driver_gemini = {
    .name = "gemini",
    .init = cmodel_init_gemini,
    .chat = cmodel_driver_chat,
    .embeddings = cmodel_driver_embeddings,
    .free = cmodel_driver_free,
};

static const csilk_ai_driver_t s_driver_dashscope = {
    .name = "dashscope",
    .init = cmodel_init_dashscope,
    .chat = cmodel_driver_chat,
    .embeddings = cmodel_driver_embeddings,
    .free = cmodel_driver_free,
};

/* ── registration ─────────────────────────────────────────────────────── */

void
_csilk_ai_cmodel_init_drivers(void)
{
    csilk_ai_register_driver(&s_driver_openai);
    csilk_ai_register_driver(&s_driver_openai_responses);
    csilk_ai_register_driver(&s_driver_anthropic);
    csilk_ai_register_driver(&s_driver_claude);
    csilk_ai_register_driver(&s_driver_ollama);
    csilk_ai_register_driver(&s_driver_gemini);
    csilk_ai_register_driver(&s_driver_dashscope);
}

bool
_csilk_ai_is_cmodel_driver(const csilk_ai_driver_t* driver)
{
    return driver != nullptr && driver->chat == cmodel_driver_chat;
}
