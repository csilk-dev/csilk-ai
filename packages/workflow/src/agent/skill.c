/**
 * @file skill.c
 * @brief Standard Agent Skill abstraction: metadata validation, progressive
 *        disclosure loading, discovery registration, and remote execution.
 *
 * @copyright MIT License
 */

#include "skill_internal.h"
#include "../workflow_internal.h"
#include "csilk/core/json/json.h"
#include "csilk/core/sync.h"
#include "csilk/core/sys_io.h"
#include "csilk/messaging/mq.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SKILL_NAME_MAX 64
#define SKILL_DESC_MAX 1024
#define SKILL_LICENSE_MAX 64
#define SKILL_COMPAT_MAX 500

#define SKILL_MAX_WF_ENTRIES 128

typedef struct {
    csilk_ai_skill_t*          sk;
    csilk_wf_t*                wf;
    csilk_wf_tool_discovery_fn prev_discovery;
    void*                      prev_user_data;
} skill_wf_entry_t;

/* --- Global registry of (wf, skill) registrations --- */
static skill_wf_entry_t g_skill_regs[SKILL_MAX_WF_ENTRIES];
static size_t           g_skill_reg_count = 0;
static csilk_mutex_t    g_skill_mutex;
static csilk_once_t     g_skill_once = CSILK_ONCE_INIT;

static void
init_skill_registry_once(void)
{
    csilk_mutex_init(&g_skill_mutex);
}

static int
ensure_skill_registry(void)
{
    csilk_once(&g_skill_once, init_skill_registry_once);
    return 0;
}

/* --- Validation --- */

static int
is_reserved_skill_name(const char* name)
{
    return strcmp(name, "anthropic") == 0 || strcmp(name, "claude") == 0;
}

int
csilk_ai_skill_validate(const csilk_skill_meta_t* m, const char* body)
{
    (void)body;
    if (!m || !m->name[0] || !m->description[0]) {
        return -1;
    }

    /* name rules */
    size_t nlen = strlen(m->name);
    if (nlen < 1 || nlen >= SKILL_NAME_MAX) {
        return -2;
    }
    int prev_hyphen = 0;
    for (size_t i = 0; i < nlen; i++) {
        char c = m->name[i];
        if (c == '-') {
            if (prev_hyphen) { /* consecutive hyphens */
                return -3;
            }
            prev_hyphen = 1;
            continue;
        }
        if (!islower((unsigned char)c) && !isdigit((unsigned char)c)) {
            return -4;
        }
        prev_hyphen = 0;
    }
    if (m->name[0] == '-' || m->name[nlen - 1] == '-') {
        return -5;
    }
    if (is_reserved_skill_name(m->name)) {
        return -6;
    }

    /* description rules */
    size_t dlen = strlen(m->description);
    if (dlen < 1 || dlen >= SKILL_DESC_MAX) {
        return -7;
    }
    for (size_t i = 0; i < dlen; i++) {
        if (m->description[i] == '<' || m->description[i] == '>') {
            return -8;
        }
    }

    /* optional field caps */
    if (m->license[0] && strlen(m->license) >= SKILL_LICENSE_MAX) {
        return -9;
    }
    if (m->compatibility[0] && strlen(m->compatibility) >= SKILL_COMPAT_MAX) {
        return -10;
    }
    return 0;
}

/* --- Lifecycle --- */

csilk_ai_skill_t*
csilk_ai_skill_new(const csilk_skill_meta_t* meta,
                   csilk_skill_backend_t     backend,
                   csilk_skill_load_fn       load,
                   void*                     user_data)
{
    if (!meta) {
        return NULL;
    }
    if (csilk_ai_skill_validate(meta, NULL) != 0) {
        return NULL;
    }
    csilk_ai_skill_t* sk = calloc(1, sizeof(csilk_ai_skill_t));
    if (!sk) {
        return NULL;
    }
    sk->meta = *meta;
    sk->backend = backend;
    sk->load = load;
    sk->user_data = user_data;
    return sk;
}

static void unregister_skill_by_ptr(csilk_ai_skill_t* sk);

static void
unregister_skills_for_wf(csilk_wf_t* wf)
{
    if (!wf) {
        return;
    }
    ensure_skill_registry();
    csilk_mutex_lock(&g_skill_mutex);
    size_t cur = 0;
    for (size_t i = 0; i < g_skill_reg_count; i++) {
        if (g_skill_regs[i].wf == wf) {
            continue;
        }
        if (cur != i) {
            g_skill_regs[cur] = g_skill_regs[i];
        }
        cur++;
    }
    g_skill_reg_count = cur;
    csilk_mutex_unlock(&g_skill_mutex);
}

void
csilk_ai_skill_free(csilk_ai_skill_t* sk)
{
    if (!sk) {
        return;
    }
    unregister_skill_by_ptr(sk);
    csilk_ai_skill_worker_unregister(sk);
    while (atomic_load(&sk->active_refs) > 0) {
        csilk_thread_yield();
    }
    /* exec_cfg strings are strdup'd copies owned by the skill. */
    free(sk->exec_cfg.root);
    free(sk->exec_cfg.env);
    free(sk);
}

/* Remove all registry entries that reference @p sk so the global registry
 * never holds a dangling pointer.  A skill may be registered on several
 * workflows; every entry referencing it is compacted out (O(n) shift,
 * preserving order of the remaining valid entries).  Called from
 * csilk_ai_skill_free before the handle is released. */
static void
unregister_skill_by_ptr(csilk_ai_skill_t* sk)
{
    if (!sk) {
        return;
    }
    ensure_skill_registry();
    csilk_mutex_lock(&g_skill_mutex);
    size_t cur = 0;
    for (size_t i = 0; i < g_skill_reg_count; i++) {
        if (g_skill_regs[i].sk == sk) {
            continue; /* drop this entry */
        }
        if (cur != i) {
            g_skill_regs[cur] = g_skill_regs[i];
        }
        cur++;
    }
    g_skill_reg_count = cur;
    csilk_mutex_unlock(&g_skill_mutex);
}

/* --- Loading --- */

char*
csilk_skill_meta_to_string(const csilk_ai_skill_t* sk)
{
    if (!sk) {
        return NULL;
    }
    size_t need = strlen(sk->meta.name) + strlen(sk->meta.description) + 16;
    char*  buf = malloc(need);
    if (!buf) {
        return NULL;
    }
    snprintf(buf, need, "{name:%s,description:%s}", sk->meta.name, sk->meta.description);
    return buf;
}

int
csilk_ai_skill_load(csilk_ai_skill_t*   sk,
                    csilk_skill_level_t level,
                    const char*         resource_path,
                    char**              out_content)
{
    if (out_content) {
        *out_content = NULL;
    }
    if (!sk || !out_content) {
        return -1;
    }
    /* L1 is intrinsic: serialize the metadata. */
    if (level == CSILK_SKILL_METADATA) {
        *out_content = csilk_skill_meta_to_string(sk);
        return *out_content ? 0 : -1;
    }
    if (!sk->load) {
        return -1;
    }
    return sk->load(sk, level, resource_path, out_content, sk->user_data);
}

/* --- Discovery registration --- */

/**
 * @brief Build a JSON result `{"skill":..,"content":..}` with @p content
 *        escaped so embedded newlines/quotes stay valid JSON.
 */
static char*
skill_json_error(const char* msg)
{
    csilk_json_t* obj = csilk_json_object();
    if (!obj) {
        return strdup("{\"error\":\"oom\"}");
    }
    if (!csilk_json_add_string(obj, "error", msg ? msg : "error")) {
        csilk_json_free(obj);
        return strdup("{\"error\":\"oom\"}");
    }
    char* out = csilk_json_serialize(obj, NULL);
    csilk_json_free(obj);
    return out ? out : strdup("{\"error\":\"oom\"}");
}

CSILK_INTERNAL char*
_csilk_skill_json_escape_result(const char* skill_name, const char* content)
{
    if (!content) {
        return NULL;
    }
    csilk_json_t* obj = csilk_json_object();
    if (!obj) {
        return NULL;
    }
    if (!csilk_json_add_string(obj, "skill", skill_name ? skill_name : "") ||
        !csilk_json_add_string(obj, "content", content)) {
        csilk_json_free(obj);
        return NULL;
    }
    char* out = csilk_json_serialize(obj, NULL);
    csilk_json_free(obj);
    return out;
}

/**
 * @brief Real trigger-tool callback for `use_skill`.
 *
 * Parses `{name, resource?}` from the LLM's arguments, resolves the named
 * skill on this workflow, and returns the loaded L2 instructions — or the L3
 * resource when `resource` is supplied — as a JSON result.  This is the
 * mechanism that turns progressive disclosure into a tool the model can call.
 */
static char*
_use_skill_resolve(csilk_wf_t* wf, const char* args_json)
{
    if (!wf) {
        return strdup("{\"error\":\"no workflow\"}");
    }

    csilk_json_t* args = csilk_json_parse(args_json ? args_json : "{}");
    const char*   raw_name = args ? csilk_json_get_string(args, "name") : NULL;
    const char*   raw_res = args ? csilk_json_get_string(args, "resource") : NULL;
    char*         name = raw_name ? strdup(raw_name) : NULL;
    char*         resource = raw_res ? strdup(raw_res) : NULL;
    if (args) {
        csilk_json_free(args);
    }
    if (!name) {
        free(name);
        free(resource);
        return strdup("{\"error\":\"missing skill name\"}");
    }

    ensure_skill_registry();
    csilk_ai_skill_t* target = NULL;
    csilk_mutex_lock(&g_skill_mutex);
    for (size_t i = 0; i < g_skill_reg_count; i++) {
        if (g_skill_regs[i].wf == wf && g_skill_regs[i].sk &&
            strcmp(g_skill_regs[i].sk->meta.name, name) == 0) {
            target = g_skill_regs[i].sk;
            atomic_fetch_add(&target->active_refs, 1);
            break;
        }
    }
    csilk_mutex_unlock(&g_skill_mutex);

    if (!target) {
        size_t ecap = strlen(name) + 32;
        char*  emsg = malloc(ecap);
        char*  r = NULL;
        if (emsg) {
            snprintf(emsg, ecap, "skill not found: %s", name);
            r = skill_json_error(emsg);
            free(emsg);
        } else {
            r = skill_json_error("skill not found");
        }
        free(name);
        free(resource);
        return r;
    }

    csilk_skill_level_t level = resource ? CSILK_SKILL_RESOURCES : CSILK_SKILL_INSTRUCTIONS;
    char*               content = NULL;
    int                 load_rc = csilk_ai_skill_load(target, level, resource, &content);
    if (load_rc != 0 || !content) {
        size_t bcap = strlen(target->meta.name) + strlen(resource ? resource : "instructions") + 32;
        char*  emsg = malloc(bcap);
        char*  r = NULL;
        if (emsg) {
            snprintf(emsg,
                     bcap,
                     "load failed: %s/%s",
                     target->meta.name,
                     resource ? resource : "instructions");
            r = skill_json_error(emsg);
            free(emsg);
        } else {
            r = skill_json_error("load failed");
        }
        atomic_fetch_sub(&target->active_refs, 1);
        free(content);
        free(name);
        free(resource);
        return r;
    }

    char* result = _csilk_skill_json_escape_result(target->meta.name, content);
    atomic_fetch_sub(&target->active_refs, 1);
    free(content);
    free(name);
    free(resource);
    return result ? result : strdup("{\"error\":\"oom\"}");
}

char*
csilk_ai_skill_run_use_skill(csilk_wf_t* wf, const char* args_json)
{
    return _use_skill_resolve(wf, args_json);
}

static char*
use_skill_trigger_fn(const char* args_json, void* user_data)
{
    csilk_wf_t* wf = (csilk_wf_t*)user_data;
    return _use_skill_resolve(wf, args_json);
}

/**
 * @brief Tool-discovery callback installed by a skill registration.
 *
 * Enumerates every skill registered on this workflow and emits a single
 * `use_skill` trigger tool whose description aggregates the available skill
 * names.
 */
static int
skill_discovery_cb(csilk_wf_t*                  wf,
                   const csilk_wf_tool_entry_t* static_tools,
                   size_t                       static_count,
                   csilk_wf_tool_entry_t**      discovered_out,
                   size_t*                      discovered_count_out,
                   void*                        user_data)
{
    (void)static_tools;
    (void)static_count;
    (void)user_data;

    int rc = ensure_skill_registry();
    (void)rc;

    /* Aggregate every skill registered on this wf into one description. */
    char   desc[1024];
    size_t pos = 0;
    pos += (size_t)snprintf(desc + pos, sizeof(desc) - pos, "Available Agent Skills: ");

    int                        found = 0;
    csilk_wf_tool_discovery_fn prev_fn = NULL;
    void*                      prev_ud = NULL;
    csilk_mutex_lock(&g_skill_mutex);
    for (size_t i = 0; i < g_skill_reg_count; i++) {
        if (g_skill_regs[i].wf != wf) {
            continue;
        }
        if (!prev_fn && g_skill_regs[i].prev_discovery) {
            prev_fn = g_skill_regs[i].prev_discovery;
            prev_ud = g_skill_regs[i].prev_user_data;
        }
        if (g_skill_regs[i].sk && pos + 1 < sizeof(desc)) {
            pos += (size_t)snprintf(desc + pos,
                                    sizeof(desc) - pos,
                                    "%s%s",
                                    found ? ", " : "",
                                    g_skill_regs[i].sk->meta.name);
            found++;
        }
    }
    csilk_mutex_unlock(&g_skill_mutex);

    csilk_wf_tool_entry_t* prev_tools = NULL;
    size_t                 prev_count = 0;
    if (prev_fn) {
        (void)prev_fn(wf, static_tools, static_count, &prev_tools, &prev_count, prev_ud);
    }

    if (found == 0) {
        *discovered_out = prev_tools;
        *discovered_count_out = prev_count;
        return 0;
    }

    size_t                 total = prev_count + 1;
    csilk_wf_tool_entry_t* out = calloc(total, sizeof(csilk_wf_tool_entry_t));
    if (!out) {
        for (size_t i = 0; i < prev_count; i++) {
            free(prev_tools[i].name);
            free(prev_tools[i].description);
            free(prev_tools[i].parameters_json);
        }
        free(prev_tools);
        *discovered_out = NULL;
        *discovered_count_out = 0;
        return -1;
    }

    if (prev_tools && prev_count > 0) {
        memcpy(out, prev_tools, sizeof(csilk_wf_tool_entry_t) * prev_count);
    }
    free(prev_tools);

    out[prev_count].name = strdup("use_skill");
    out[prev_count].description = strdup(desc);
    char schema[512];
    snprintf(schema,
             sizeof(schema),
             "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\","
             "\"description\":\"the skill name\"}},\"required\":[\"name\"]}");
    out[prev_count].parameters_json = strdup(schema);
    out[prev_count].fn = use_skill_trigger_fn;
    out[prev_count].user_data = wf;

    *discovered_out = out;
    *discovered_count_out = total;
    return 0;
}

int
csilk_ai_skill_register(csilk_wf_t* wf, csilk_ai_skill_t* sk)
{
    if (!wf || !sk) {
        return -1;
    }
    if (ensure_skill_registry() != 0) {
        return -1;
    }

    csilk_wf_tool_discovery_fn prev_fn = NULL;
    void*                      prev_ud = NULL;
    csilk_mutex_lock(&wf->monitor_mutex);
    if (wf->tool_discovery != skill_discovery_cb) {
        prev_fn = wf->tool_discovery;
        prev_ud = wf->tool_discovery_user_data;
        wf->tool_discovery = skill_discovery_cb;
        wf->tool_discovery_user_data = wf;
    }
    wf->skill_unregister_fn = unregister_skills_for_wf;
    csilk_mutex_unlock(&wf->monitor_mutex);

    csilk_mutex_lock(&g_skill_mutex);
    if (g_skill_reg_count >= SKILL_MAX_WF_ENTRIES) {
        csilk_mutex_unlock(&g_skill_mutex);
        return -1;
    }
    skill_wf_entry_t* e = &g_skill_regs[g_skill_reg_count];
    e->sk = sk;
    e->wf = wf;
    e->prev_discovery = prev_fn;
    e->prev_user_data = prev_ud;
    g_skill_reg_count++;
    csilk_mutex_unlock(&g_skill_mutex);

    return 0;
}
