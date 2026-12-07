/**
 * Copyright (c) 2026 yanrbts
 *
 * Industrial-grade JSON configuration loader using cJSON and module-native
 * configuration structures.
 */

#include "lib_cfg.h"
#include "lib_error.h"
#include "util.h"
#include "cJSON.h"

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define CFG_MAX_FILE_BYTES     (1024u * 1024u)
#define CFG_MAX_TOOL_OVERRIDES 128u
#define CFG_MAX_BUF_BYTES      (64u * 1024u * 1024u)

#define CFG_DEF_HTTP_TO_MS     180000
#define CFG_DEF_HTTP_MAX_RESP  (1024u * 1024u)
#define CFG_DEF_HTTP_MAX_HDR   64u
#define CFG_DEF_HTTP_POLL_MS   50

#define CFG_DEF_LLM_ENDPOINT   "http://192.168.110.16:11434/v1/chat/completions"
#define CFG_DEF_LLM_MODEL      "gemma4:e4b"
#define CFG_DEF_LLM_TO_MS      180000
#define CFG_DEF_LLM_MAX_RESP   (1024u * 1024u)
#define CFG_DEF_LLM_TEMP       0.1

#define CFG_DEF_EXEC_CTR       "strix-pentest-sandbox"
#define CFG_DEF_EXEC_SCOPE     "192.168.56.10"
#define CFG_DEF_EXEC_TO_S      90
#define CFG_DEF_EXEC_DEF_OUT   16384u
#define CFG_DEF_EXEC_HARD_OUT  (256u * 1024u)

#define CFG_DEF_AGENT_NAME     "pentest_worker"
#define CFG_DEF_AGENT_ROLE     "pentest_recon"
#define CFG_DEF_AGENT_STEPS    12u

#define CFG_DEF_LOOP_NAME      "pentest_loop"
#define CFG_DEF_LOOP_STEPS     24u
#define CFG_DEF_LOOP_INBOX     64u

#define CFG_MAX_ACTIVE_SKILLS  128u
#define CFG_DEF_SKILL_ENABLED  1
#define CFG_DEF_SKILL_INJECT   1
#define CFG_DEF_SKILL_DIR      "./skills"
/**
 * Free a heap string stored in a const char* field.
 *
 * @param[in] p  Pointer previously allocated with lib_strdup_ex (NULL-safe).
 */
static inline void cfg_free_const_str(const char *p)
{
    if (p == NULL) {
        return;
    }
    free((void *)(uintptr_t)p);
}

/**
 * Check that a JSON number is finite (not NaN or +/-Inf).
 *
 * @param[in] val  Double value extracted from cJSON.
 * @return         1 if finite, 0 otherwise.
 */
static inline int cfg_is_finite_num(double val)
{
    return isfinite(val) ? 1 : 0;
}

/**
 * Assign a const char* field from a JSON string property.
 *
 * @param[in,out] dst          Destination pointer in module config struct.
 * @param[in]     obj          Parent JSON object.
 * @param[in]     key          JSON key name.
 * @param[in]     allow_empty  If non-zero, an empty string "" frees and sets *dst = NULL;
 *                             if zero, an empty string "" leaves *dst unchanged.
 * @return                     LIB_CFG_OK on success, or LIB_CFG_ERR_MEM / LIB_CFG_ERR_SCHEMA.
 */
static lib_cfg_err_t cfg_set_const_str(const char **dst,
                                       const cJSON *obj,
                                       const char  *key,
                                       int          allow_empty)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    char        *copy = NULL;
    int          oom  = 0;

    if (item == NULL || cJSON_IsNull(item)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "config key '%s' must be a string", key);
        return LIB_CFG_ERR_SCHEMA;
    }
    if (item->valuestring[0] == '\0') {
        if (allow_empty) {
            cfg_free_const_str(*dst);
            *dst = NULL;
        }
        return LIB_CFG_OK;
    }

    copy = lib_strdup_ex(item->valuestring, &oom);
    if (lib_unlikely(oom || copy == NULL)) {
        free(copy);
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_NOMEM,
                         "failed to allocate string for config key '%s'", key);
        return LIB_CFG_ERR_MEM;
    }

    cfg_free_const_str(*dst);
    *dst = copy;
    return LIB_CFG_OK;
}

/**
 * Assign a mutable char* field from a JSON string property.
 *
 * @param[in,out] dst          Destination mutable string pointer.
 * @param[in]     obj          Parent JSON object.
 * @param[in]     key          JSON key name.
 * @param[in]     allow_empty  If non-zero, "" frees and sets *dst = NULL.
 * @return                     LIB_CFG_OK on success, or LIB_CFG_ERR_MEM / LIB_CFG_ERR_SCHEMA.
 */
static lib_cfg_err_t cfg_set_mut_str(char       **dst,
                                     const cJSON *obj,
                                     const char  *key,
                                     int          allow_empty)
{
    const char   *tmp = *dst;
    lib_cfg_err_t rc  = cfg_set_const_str(&tmp, obj, key, allow_empty);
    if (rc == LIB_CFG_OK) {
        *dst = (char *)(uintptr_t)tmp;
    }
    return rc;
}

/**
 * Parse and clamp an int field from a finite JSON number property.
 *
 * @param[in]     obj    Parent JSON object.
 * @param[in]     key    JSON key name.
 * @param[in,out] dst    Destination int field.
 * @param[in]     min_v  Lower bound after parsing.
 * @param[in]     max_v  Upper bound after parsing.
 * @return               LIB_CFG_OK on success, or LIB_CFG_ERR_SCHEMA.
 */
static lib_cfg_err_t cfg_set_int(const cJSON *obj,
                                 const char  *key,
                                 int         *dst,
                                 int          min_v,
                                 int          max_v)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);
    double       raw  = 0.0;

    if (item == NULL || cJSON_IsNull(item)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsNumber(item) || !cfg_is_finite_num(item->valuedouble)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "config key '%s' must be a finite number", key);
        return LIB_CFG_ERR_SCHEMA;
    }

    raw = item->valuedouble;
    if (raw < (double)min_v) {
        *dst = min_v;
    } else if (raw > (double)max_v) {
        *dst = max_v;
    } else {
        *dst = (int)raw;
    }
    return LIB_CFG_OK;
}

/**
 * Parse and clamp a size_t field from a non-negative finite JSON number property.
 *
 * @param[in]     obj    Parent JSON object.
 * @param[in]     key    JSON key name.
 * @param[in,out] dst    Destination size_t field.
 * @param[in]     max_v  Upper bound after parsing.
 * @return               LIB_CFG_OK on success, or LIB_CFG_ERR_SCHEMA.
 */
static lib_cfg_err_t cfg_set_size(const cJSON *obj,
                                  const char  *key,
                                  size_t      *dst,
                                  size_t       max_v)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);

    if (item == NULL || cJSON_IsNull(item)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsNumber(item) || !cfg_is_finite_num(item->valuedouble) ||
        item->valuedouble < 0.0) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "config key '%s' must be a non-negative number", key);
        return LIB_CFG_ERR_SCHEMA;
    }

    *dst = (item->valuedouble > (double)max_v) ? max_v : (size_t)item->valuedouble;
    return LIB_CFG_OK;
}

/**
 * Parse a JSON boolean property into an integer flag.
 *
 * @param[in]     obj  Parent JSON object.
 * @param[in]     key  JSON key name.
 * @param[in,out] dst  Destination int flag (0 or 1).
 * @return             LIB_CFG_OK on success, or LIB_CFG_ERR_SCHEMA.
 */
static lib_cfg_err_t cfg_set_bool(const cJSON *obj,
                                  const char  *key,
                                  int         *dst)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, key);

    if (item == NULL || cJSON_IsNull(item)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsBool(item)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "config key '%s' must be a boolean", key);
        return LIB_CFG_ERR_SCHEMA;
    }

    *dst = cJSON_IsTrue(item) ? 1 : 0;
    return LIB_CFG_OK;
}

/**
 * Convert scope_mode string ("none", "contains", "prefix") into lib_exec_scope_mode_t.
 *
 * @param[in]  mode_str  Mode string from JSON.
 * @param[out] out_mode  Output scope mode enum.
 * @return               LIB_CFG_OK on valid mode, or LIB_CFG_ERR_SCHEMA.
 */
static lib_cfg_err_t cfg_parse_scope_mode(const char            *mode_str,
                                          lib_exec_scope_mode_t *out_mode)
{
    if (strcmp(mode_str, "none") == 0) {
        *out_mode = LIB_EXEC_SCOPE_NONE;
        return LIB_CFG_OK;
    }
    if (strcmp(mode_str, "contains") == 0) {
        *out_mode = LIB_EXEC_SCOPE_CONTAINS;
        return LIB_CFG_OK;
    }
    if (strcmp(mode_str, "prefix") == 0) {
        *out_mode = LIB_EXEC_SCOPE_PREFIX;
        return LIB_CFG_OK;
    }

    lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                     "invalid scope_mode '%s' (expected none|contains|prefix)", mode_str);
    return LIB_CFG_ERR_SCHEMA;
}

/**
 * Parse "http" section into lib_http_cfg_t.
 *
 * @param[in,out] http  Target HTTP configuration struct.
 * @param[in]     root  Root JSON object.
 * @return              LIB_CFG_OK on success, or an error code.
 */
static lib_cfg_err_t cfg_parse_http(lib_http_cfg_t *http, const cJSON *root)
{
    const cJSON  *sec = cJSON_GetObjectItemCaseSensitive(root, "http");
    lib_cfg_err_t rc  = LIB_CFG_OK;

    if (sec == NULL || cJSON_IsNull(sec)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsObject(sec)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "'http' section must be a JSON object");
        return LIB_CFG_ERR_SCHEMA;
    }

    rc = cfg_set_int(sec, "timeout_ms", &http->timeout_ms, 1, 600000);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_size(sec, "max_resp_sz", &http->max_resp_sz, CFG_MAX_BUF_BYTES);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_size(sec, "max_hdr_cnt", &http->max_hdr_cnt, 4096u);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_int(sec, "poll_step_ms", &http->poll_step_ms, 1, 10000);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_const_str(&http->ca_path, sec, "ca_path", 1);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_bool(sec, "tls_skip_verify", &http->tls_skip_verify);
    if (rc != LIB_CFG_OK) return rc;

    return LIB_CFG_OK;
}

/**
 * Parse "llm" section into lib_llm_cfg_t.
 *
 * @param[in,out] llm   Target LLM configuration struct.
 * @param[in]     root  Root JSON object.
 * @return              LIB_CFG_OK on success, or an error code.
 */
static lib_cfg_err_t cfg_parse_llm(lib_llm_cfg_t *llm, const cJSON *root)
{
    const cJSON  *sec  = cJSON_GetObjectItemCaseSensitive(root, "llm");
    const cJSON  *temp = NULL;
    lib_cfg_err_t rc   = LIB_CFG_OK;

    if (sec == NULL || cJSON_IsNull(sec)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsObject(sec)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "'llm' section must be a JSON object");
        return LIB_CFG_ERR_SCHEMA;
    }

    rc = cfg_set_const_str(&llm->endpoint, sec, "endpoint", 0);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_const_str(&llm->api_key, sec, "api_key", 1);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_const_str(&llm->model, sec, "model", 0);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_int(sec, "timeout_ms", &llm->timeout_ms, 1, 600000);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_size(sec, "max_resp_sz", &llm->max_resp_sz, CFG_MAX_BUF_BYTES);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_int(sec, "max_tokens", &llm->max_tokens, -1, 1048576);
    if (rc != LIB_CFG_OK) return rc;

    temp = cJSON_GetObjectItemCaseSensitive(sec, "temperature");
    if (temp != NULL && !cJSON_IsNull(temp)) {
        if (!cJSON_IsNumber(temp) || !cfg_is_finite_num(temp->valuedouble) ||
            temp->valuedouble > 2.0) {
            lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                             "llm.temperature must be <= 2.0 (< 0 omits field)");
            return LIB_CFG_ERR_SCHEMA;
        }
        llm->temperature = temp->valuedouble;
    }

    if (llm->endpoint == NULL || llm->endpoint[0] == '\0' ||
        llm->model == NULL || llm->model[0] == '\0') {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "llm.endpoint and llm.model must be non-empty strings");
        return LIB_CFG_ERR_SCHEMA;
    }

    return LIB_CFG_OK;
}

/**
 * Parse "exec" (or fallback "sandbox") section into lib_exec_cfg_t.
 *
 * @param[in,out] exec  Target execution configuration struct.
 * @param[in]     root  Root JSON object.
 * @return              LIB_CFG_OK on success, or an error code.
 */
static lib_cfg_err_t cfg_parse_exec(lib_exec_cfg_t *exec, const cJSON *root)
{
    const cJSON  *sec   = cJSON_GetObjectItemCaseSensitive(root, "exec");
    const cJSON  *smode = NULL;
    lib_cfg_err_t rc    = LIB_CFG_OK;

    if (sec == NULL || cJSON_IsNull(sec)) {
        sec = cJSON_GetObjectItemCaseSensitive(root, "sandbox");
    }
    if (sec == NULL || cJSON_IsNull(sec)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsObject(sec)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "'exec' section must be a JSON object");
        return LIB_CFG_ERR_SCHEMA;
    }

    rc = cfg_set_const_str(&exec->container_id, sec, "container_id", 0);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_const_str(&exec->allowed_scope, sec, "allowed_scope", 1);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_int(sec, "default_timeout_s", &exec->default_timeout_s, 1, 86400);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_size(sec, "default_max_out", &exec->default_max_out, CFG_MAX_BUF_BYTES);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_size(sec, "hard_max_out", &exec->hard_max_out, CFG_MAX_BUF_BYTES);
    if (rc != LIB_CFG_OK) return rc;

    smode = cJSON_GetObjectItemCaseSensitive(sec, "scope_mode");
    if (smode != NULL && !cJSON_IsNull(smode)) {
        if (!cJSON_IsString(smode) || smode->valuestring == NULL) {
            lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                             "exec.scope_mode must be a string");
            return LIB_CFG_ERR_SCHEMA;
        }
        rc = cfg_parse_scope_mode(smode->valuestring, &exec->scope_mode);
        if (rc != LIB_CFG_OK) return rc;
    }

    if (exec->container_id == NULL || exec->container_id[0] == '\0') {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "exec.container_id must be non-empty");
        return LIB_CFG_ERR_SCHEMA;
    }
    if (exec->hard_max_out == 0u) {
        exec->hard_max_out = CFG_DEF_EXEC_HARD_OUT;
    }
    if (exec->default_max_out == 0u) {
        exec->default_max_out = (CFG_DEF_EXEC_DEF_OUT <= exec->hard_max_out)
                                    ? CFG_DEF_EXEC_DEF_OUT
                                    : exec->hard_max_out;
    }
    if (exec->default_max_out > exec->hard_max_out) {
        exec->default_max_out = exec->hard_max_out;
    }

    return LIB_CFG_OK;
}

/**
 * Parse "agent" section into lib_agent_cfg_t and next_agent routing field.
 *
 * @param[in,out] cfg   Top-level configuration struct.
 * @param[in]     root  Root JSON object.
 * @return              LIB_CFG_OK on success, or an error code.
 */
static lib_cfg_err_t cfg_parse_agent(lib_cfg_t *cfg, const cJSON *root)
{
    const cJSON  *sec = cJSON_GetObjectItemCaseSensitive(root, "agent");
    lib_cfg_err_t rc  = LIB_CFG_OK;

    if (sec == NULL || cJSON_IsNull(sec)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsObject(sec)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "'agent' section must be a JSON object");
        return LIB_CFG_ERR_SCHEMA;
    }

    rc = cfg_set_const_str(&cfg->agent.name, sec, "name", 0);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_const_str(&cfg->agent.role_tag, sec, "role_tag", 1);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_size(sec, "max_steps", &cfg->agent.max_steps, 100000u);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_bool(sec, "stop_on_tool_err", &cfg->agent.stop_on_tool_err);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_mut_str(&cfg->next_agent, sec, "next_agent", 1);
    if (rc != LIB_CFG_OK) return rc;

    if (cfg->agent.name == NULL || cfg->agent.name[0] == '\0') {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "agent.name must be non-empty");
        return LIB_CFG_ERR_SCHEMA;
    }
    if (cfg->agent.max_steps == 0u) {
        cfg->agent.max_steps = CFG_DEF_AGENT_STEPS;
    }

    return LIB_CFG_OK;
}

/**
 * Parse "loop" section into lib_loop_cfg_t.
 *
 * @param[in,out] loop  Target loop configuration struct.
 * @param[in]     root  Root JSON object.
 * @return              LIB_CFG_OK on success, or an error code.
 */
static lib_cfg_err_t cfg_parse_loop(lib_loop_cfg_t *loop, const cJSON *root)
{
    const cJSON  *sec = cJSON_GetObjectItemCaseSensitive(root, "loop");
    lib_cfg_err_t rc  = LIB_CFG_OK;

    if (sec == NULL || cJSON_IsNull(sec)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsObject(sec)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "'loop' section must be a JSON object");
        return LIB_CFG_ERR_SCHEMA;
    }

    rc = cfg_set_const_str(&loop->name, sec, "name", 1);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_size(sec, "max_total_steps", &loop->max_total_steps, 100000u);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_size(sec, "max_inbox_msgs", &loop->max_inbox_msgs, 100000u);
    if (rc != LIB_CFG_OK) return rc;
    rc = cfg_set_bool(sec, "stop_on_err", &loop->stop_on_err);
    if (rc != LIB_CFG_OK) return rc;

    if (loop->max_total_steps == 0u) {
        loop->max_total_steps = CFG_DEF_LOOP_STEPS;
    }
    if (loop->max_inbox_msgs == 0u) {
        loop->max_inbox_msgs = CFG_DEF_LOOP_INBOX;
    }

    return LIB_CFG_OK;
}

/**
 * Parse optional "tools" override array into lib_cfg_tool_override_t entries.
 *
 * @param[in,out] cfg   Top-level configuration struct.
 * @param[in]     root  Root JSON object.
 * @return              LIB_CFG_OK on success, or an error code.
 */
static lib_cfg_err_t cfg_parse_tools(lib_cfg_t *cfg, const cJSON *root)
{
    const cJSON             *arr   = cJSON_GetObjectItemCaseSensitive(root, "tools");
    lib_cfg_tool_override_t *items = NULL;
    int                      cnt   = 0;
    int                      i     = 0;
    size_t                   out_i = 0u;

    if (arr == NULL || cJSON_IsNull(arr)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsArray(arr)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "'tools' section must be a JSON array");
        return LIB_CFG_ERR_SCHEMA;
    }

    cnt = cJSON_GetArraySize(arr);
    if (cnt <= 0) {
        return LIB_CFG_OK;
    }
    if ((size_t)cnt > CFG_MAX_TOOL_OVERRIDES) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "'tools' array exceeds max allowed entries (%u)",
                         (unsigned)CFG_MAX_TOOL_OVERRIDES);
        return LIB_CFG_ERR_SCHEMA;
    }

    items = (lib_cfg_tool_override_t *)calloc((size_t)cnt, sizeof(*items));
    if (lib_unlikely(items == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_NOMEM,
                         "failed to allocate tool overrides array");
        return LIB_CFG_ERR_MEM;
    }

    for (i = 0; i < cnt; i++) {
        const cJSON             *elem = cJSON_GetArrayItem(arr, i);
        lib_cfg_tool_override_t *dst  = &items[out_i];
        const cJSON             *jen  = NULL;
        lib_cfg_err_t            rc   = LIB_CFG_OK;

        if (!cJSON_IsObject(elem)) {
            lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                             "tools[%d] must be a JSON object", i);
            rc = LIB_CFG_ERR_SCHEMA;
            goto fail;
        }

        dst->enabled = 1;
        rc = cfg_set_mut_str(&dst->name, elem, "name", 0);
        if (rc != LIB_CFG_OK) goto fail;
        if (dst->name == NULL || dst->name[0] == '\0') {
            lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                             "tools[%d] missing non-empty 'name'", i);
            rc = LIB_CFG_ERR_SCHEMA;
            goto fail;
        }

        rc = cfg_set_mut_str(&dst->desc, elem, "desc", 1);
        if (rc != LIB_CFG_OK) goto fail;
        rc = cfg_set_mut_str(&dst->tag, elem, "tag", 1);
        if (rc != LIB_CFG_OK) goto fail;

        jen = cJSON_GetObjectItemCaseSensitive(elem, "enabled");
        if (jen != NULL && !cJSON_IsNull(jen)) {
            if (!cJSON_IsBool(jen)) {
                lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                                 "tools[%d].enabled must be boolean", i);
                rc = LIB_CFG_ERR_SCHEMA;
                goto fail;
            }
            dst->enabled     = cJSON_IsTrue(jen) ? 1 : 0;
            dst->has_enabled = 1;
        }

        rc = cfg_set_int(elem, "timeout_s", &dst->timeout_s, 0, 86400);
        if (rc != LIB_CFG_OK) goto fail;
        rc = cfg_set_size(elem, "max_out_b", &dst->max_out_b, CFG_MAX_BUF_BYTES);
        if (rc != LIB_CFG_OK) goto fail;

        out_i++;
        continue;

    fail:
        for (size_t k = 0u; k <= out_i; k++) {
            free(items[k].name);
            free(items[k].desc);
            free(items[k].tag);
        }
        free(items);
        return rc;
    }

    cfg->tool_overrides    = items;
    cfg->tool_override_cnt = out_i;
    return LIB_CFG_OK;
}

/**
- Free heap resources owned by lib_skill_cfg_t.
 *
- @param[in,out] sk  Skill configuration struct (NULL-safe).
 */
static void cfg_free_skill(lib_skill_cfg_t *sk)
{
    size_t i = 0u;

    if (sk == NULL) {
        return;
    }

    free(sk->dir);
    sk->dir = NULL;

    if (sk->active != NULL) {
        for (i = 0u; i < sk->active_cnt; i++) {
            free(sk->active[i]);
        }
        free(sk->active);
        sk->active = NULL;
    }
    sk->active_cnt = 0u;
}

/**
- Parse "skills" (or fallback "skill") section into lib_skill_cfg_t.
 *
- @param[in,out] sk    Target skill configuration struct.
- @param[in]     root  Root JSON object.
- @return              LIB_CFG_OK on success, or an error code.
 */
static lib_cfg_err_t cfg_parse_skill(lib_skill_cfg_t *sk, const cJSON *root)
{
    const cJSON  *sec    = cJSON_GetObjectItemCaseSensitive(root, "skills");
    const cJSON  *act    = NULL;
    char        **list   = NULL;
    int           cnt    = 0;
    int           i      = 0;
    size_t        out_i  = 0u;
    lib_cfg_err_t rc     = LIB_CFG_OK;

    if (sec == NULL || cJSON_IsNull(sec)) {
        sec = cJSON_GetObjectItemCaseSensitive(root, "skill");
    }
    if (sec == NULL || cJSON_IsNull(sec)) {
        return LIB_CFG_OK;
    }

    if (!cJSON_IsObject(sec)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "'skills' section must be a JSON object");
        return LIB_CFG_ERR_SCHEMA;
    }

    rc = cfg_set_bool(sec, "enabled", &sk->enabled);
    if (rc != LIB_CFG_OK) return rc;

    rc = cfg_set_mut_str(&sk->dir, sec, "dir", 1);
    if (rc != LIB_CFG_OK) return rc;

    rc = cfg_set_bool(sec, "auto_inject", &sk->auto_inject);
    if (rc != LIB_CFG_OK) return rc;

    act = cJSON_GetObjectItemCaseSensitive(sec, "active");
    if (act == NULL || cJSON_IsNull(act)) {
        return LIB_CFG_OK;
    }
    if (!cJSON_IsArray(act)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "skills.active must be a JSON array");
        return LIB_CFG_ERR_SCHEMA;
    }

    cnt = cJSON_GetArraySize(act);
    if (cnt <= 0) {
        cfg_free_skill(sk);
        return LIB_CFG_OK;
    }
    if ((size_t)cnt > CFG_MAX_ACTIVE_SKILLS) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "skills.active exceeds max allowed entries (%u)",
                         (unsigned)CFG_MAX_ACTIVE_SKILLS);
        return LIB_CFG_ERR_SCHEMA;
    }

    list = (char **)calloc((size_t)cnt, sizeof(*list));
    if (lib_unlikely(list == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_NOMEM,
                         "failed to allocate skills.active array");
        return LIB_CFG_ERR_MEM;
    }

    for (i = 0; i < cnt; i++) {
        const cJSON *elem = cJSON_GetArrayItem(act, i);
        int          oom  = 0;

        if (!cJSON_IsString(elem) || elem->valuestring == NULL ||
            elem->valuestring[0] == '\0') {
            lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                             "skills.active[%d] must be a non-empty string", i);
            rc = LIB_CFG_ERR_SCHEMA;
            goto fail_active;
        }

        list[out_i] = lib_strdup_ex(elem->valuestring, &oom);
        if (lib_unlikely(oom || list[out_i] == NULL)) {
            free(list[out_i]);
            lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_NOMEM,
                             "failed to allocate skills.active[%d]", i);
            rc = LIB_CFG_ERR_MEM;
            goto fail_active;
        }
        out_i++;
    }

    /* Replace any prior active list cleanly */
    if (sk->active != NULL) {
        for (size_t k = 0u; k < sk->active_cnt; k++) {
            free(sk->active[k]);
        }
        free(sk->active);
    }
    sk->active     = list;
    sk->active_cnt = out_i;
    return LIB_CFG_OK;

fail_active:
    for (size_t k = 0u; k < out_i; k++) {
        free(list[k]);
    }
    free(list);
    return rc;
}

lib_cfg_err_t lib_cfg_init_defaults(lib_cfg_t *cfg)
{
    int oom = 0;

    if (lib_unlikely(cfg == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "lib_cfg_init_defaults received NULL cfg");
        return LIB_CFG_ERR_ARG;
    }

    memset(cfg, 0, sizeof(*cfg));

    cfg->http.timeout_ms   = CFG_DEF_HTTP_TO_MS;
    cfg->http.max_resp_sz  = CFG_DEF_HTTP_MAX_RESP;
    cfg->http.max_hdr_cnt  = CFG_DEF_HTTP_MAX_HDR;
    cfg->http.poll_step_ms = CFG_DEF_HTTP_POLL_MS;

    cfg->llm.endpoint    = lib_strdup_ex(CFG_DEF_LLM_ENDPOINT, &oom);
    cfg->llm.model       = lib_strdup_ex(CFG_DEF_LLM_MODEL, &oom);
    cfg->llm.timeout_ms  = CFG_DEF_LLM_TO_MS;
    cfg->llm.max_resp_sz = CFG_DEF_LLM_MAX_RESP;
    cfg->llm.temperature = CFG_DEF_LLM_TEMP;

    cfg->exec.container_id      = lib_strdup_ex(CFG_DEF_EXEC_CTR, &oom);
    cfg->exec.allowed_scope     = lib_strdup_ex(CFG_DEF_EXEC_SCOPE, &oom);
    cfg->exec.scope_mode        = LIB_EXEC_SCOPE_CONTAINS;
    cfg->exec.default_timeout_s = CFG_DEF_EXEC_TO_S;
    cfg->exec.default_max_out   = CFG_DEF_EXEC_DEF_OUT;
    cfg->exec.hard_max_out      = CFG_DEF_EXEC_HARD_OUT;

    cfg->agent.name      = lib_strdup_ex(CFG_DEF_AGENT_NAME, &oom);
    cfg->agent.role_tag  = lib_strdup_ex(CFG_DEF_AGENT_ROLE, &oom);
    cfg->agent.max_steps = CFG_DEF_AGENT_STEPS;

    cfg->loop.name            = lib_strdup_ex(CFG_DEF_LOOP_NAME, &oom);
    cfg->loop.max_total_steps = CFG_DEF_LOOP_STEPS;
    cfg->loop.max_inbox_msgs  = CFG_DEF_LOOP_INBOX;

    cfg->skill.enabled     = CFG_DEF_SKILL_ENABLED;
    cfg->skill.auto_inject = CFG_DEF_SKILL_INJECT;
    cfg->skill.dir         = lib_strdup_ex(CFG_DEF_SKILL_DIR, &oom);

    if (lib_unlikely(oom || cfg->llm.endpoint == NULL || cfg->llm.model == NULL ||
                     cfg->exec.container_id == NULL || cfg->agent.name == NULL ||
                     cfg->loop.name == NULL || cfg->skill.dir == NULL)) {
        lib_cfg_free(cfg);
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_NOMEM,
                         "failed to allocate default configuration strings");
        return LIB_CFG_ERR_MEM;
    }

    return LIB_CFG_OK;
}

lib_cfg_err_t lib_cfg_load_json(const char *json_str, lib_cfg_t *out_cfg)
{
    cJSON        *root = NULL;
    lib_cfg_err_t rc   = LIB_CFG_OK;

    if (lib_unlikely(json_str == NULL || out_cfg == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "lib_cfg_load_json received NULL argument");
        return LIB_CFG_ERR_ARG;
    }

    memset(out_cfg, 0, sizeof(*out_cfg));

    rc = lib_cfg_init_defaults(out_cfg);
    if (lib_unlikely(rc != LIB_CFG_OK)) {
        return rc;
    }

    root = cJSON_Parse(json_str);
    if (lib_unlikely(root == NULL)) {
        rc = LIB_CFG_ERR_PARSE;
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "failed to parse JSON configuration");
        goto fail;
    }

    if (lib_unlikely(!cJSON_IsObject(root))) {
        rc = LIB_CFG_ERR_SCHEMA;
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "JSON configuration root must be an object");
        goto fail;
    }

    rc = cfg_parse_http(&out_cfg->http, root);
    if (rc != LIB_CFG_OK) goto fail;

    rc = cfg_parse_llm(&out_cfg->llm, root);
    if (rc != LIB_CFG_OK) goto fail;

    /* Sync http timeout with llm timeout when http.timeout_ms was not explicitly set */
    if (cJSON_GetObjectItemCaseSensitive(root, "http") == NULL && out_cfg->llm.timeout_ms > 0) {
        out_cfg->http.timeout_ms = out_cfg->llm.timeout_ms;
    }

    rc = cfg_parse_exec(&out_cfg->exec, root);
    if (rc != LIB_CFG_OK) goto fail;

    rc = cfg_parse_agent(out_cfg, root);
    if (rc != LIB_CFG_OK) goto fail;

    rc = cfg_parse_loop(&out_cfg->loop, root);
    if (rc != LIB_CFG_OK) goto fail;

    rc = cfg_parse_tools(out_cfg, root);
    if (rc != LIB_CFG_OK) goto fail;

    rc = cfg_parse_skill(&out_cfg->skill, root);
    if (rc != LIB_CFG_OK) goto fail;

    cJSON_Delete(root);
    return LIB_CFG_OK;

fail:
    if (root != NULL) {
        cJSON_Delete(root);
    }
    lib_cfg_free(out_cfg);
    return rc;
}

lib_cfg_err_t lib_cfg_load_file(const char *path, lib_cfg_t *out_cfg)
{
    struct stat   st;
    FILE         *fp    = NULL;
    char         *buf   = NULL;
    size_t        nread = 0u;
    lib_cfg_err_t rc    = LIB_CFG_OK;

    if (lib_unlikely(path == NULL || path[0] == '\0' || out_cfg == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "lib_cfg_load_file received invalid arguments");
        return LIB_CFG_ERR_ARG;
    }

    if (stat(path, &st) != 0) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_IO,
                         "stat failed on config file '%s' (errno=%d)", path, errno);
        return LIB_CFG_ERR_IO;
    }
    if (!S_ISREG(st.st_mode)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_IO,
                         "config path '%s' is not a regular file", path);
        return LIB_CFG_ERR_IO;
    }
    if (st.st_size < 0 || (size_t)st.st_size > CFG_MAX_FILE_BYTES) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "config file '%s' exceeds maximum size (%u bytes)",
                         path, (unsigned)CFG_MAX_FILE_BYTES);
        return LIB_CFG_ERR_SCHEMA;
    }

    fp = fopen(path, "rb");
    if (fp == NULL) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_IO,
                         "failed to open config file '%s' (errno=%d)", path, errno);
        return LIB_CFG_ERR_IO;
    }

    buf = (char *)malloc((size_t)st.st_size + 1u);
    if (buf == NULL) {
        (void)fclose(fp);
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_NOMEM,
                         "failed to allocate buffer for config file '%s'", path);
        return LIB_CFG_ERR_MEM;
    }

    nread = fread(buf, 1u, (size_t)st.st_size, fp);
    (void)fclose(fp);
    if (nread != (size_t)st.st_size) {
        free(buf);
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_IO,
                         "short read while reading config file '%s'", path);
        return LIB_CFG_ERR_IO;
    }
    buf[nread] = '\0';

    rc = lib_cfg_load_json(buf, out_cfg);
    free(buf);
    return rc;
}

void lib_cfg_free(lib_cfg_t *cfg)
{
    size_t i = 0u;

    if (cfg == NULL) {
        return;
    }

    cfg_free_const_str(cfg->http.ca_path);

    cfg_free_const_str(cfg->llm.endpoint);
    cfg_free_const_str(cfg->llm.api_key);
    cfg_free_const_str(cfg->llm.model);

    cfg_free_const_str(cfg->exec.container_id);
    cfg_free_const_str(cfg->exec.allowed_scope);

    cfg_free_const_str(cfg->agent.name);
    cfg_free_const_str(cfg->agent.role_tag);
    free(cfg->next_agent);

    cfg_free_const_str(cfg->loop.name);

    if (cfg->tool_overrides != NULL) {
        for (i = 0u; i < cfg->tool_override_cnt; i++) {
            free(cfg->tool_overrides[i].name);
            free(cfg->tool_overrides[i].desc);
            free(cfg->tool_overrides[i].tag);
        }
        free(cfg->tool_overrides);
    }

    cfg_free_skill(&cfg->skill);

    memset(cfg, 0, sizeof(*cfg));
}

const lib_cfg_tool_override_t *lib_cfg_find_tool_override(
    const lib_cfg_t *cfg,
    const char      *name)
{
    size_t i = 0u;

    if (cfg == NULL || name == NULL || cfg->tool_overrides == NULL) {
        return NULL;
    }
    for (i = 0u; i < cfg->tool_override_cnt; i++) {
        if (cfg->tool_overrides[i].name != NULL &&
            strcmp(cfg->tool_overrides[i].name, name) == 0) {
            return &cfg->tool_overrides[i];
        }
    }
    return NULL;
}