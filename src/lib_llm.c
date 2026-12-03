/**
 * Copyright (c) 2026 yanrbts
 *
 * This library is free software; you can redistribute it and/or modify it
 * 
 * Example output:
 * {
 *   "model": "gpt-4o-mini",
 *   "temperature": 0.2,
 *   "max_tokens": 1024,
 *   "messages": [
 *     {
 *       "role": "system",
 *       "content": "You are a helpful assistant."
 *     },
 *     {
 *       "role": "user",
 *       "content": "What is the weather in Paris?"
 *     },
 *     {
 *       "role": "assistant",
 *       "content": null,
 *       "tool_calls": [
 *         {
 *           "id": "call_01",
 *           "type": "function",
 *           "function": {
 *             "name": "get_weather",
 *             "arguments": "{\"city\":\"Paris\"}"
 *           }
 *         }
 *       ]
 *     },
 *     {
 *       "role": "tool",
 *       "content": "{\"temp_c\":14}",
 *       "tool_call_id": "call_01"
 *     }
 *   ],
 *   "tools": [
 *     {
 *       "type": "function",
 *       "function": {
 *         "name": "get_weather",
 *         "description": "Get current weather by city",
 *         "parameters": {
 *           "type": "object",
 *           "properties": {
 *             "city": { "type": "string" }
 *           },
 *           "required": ["city"]
 *         }
 *       }
 *     }
 *   ]
 * }
 */

#include "lib_llm.h"
#include "lib_error.h"
#include "util.h"
#include "cJSON.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LIB_LLM_DEF_TIMEOUT_MS 30000
#define LIB_LLM_DEF_MAX_RESP   (16u * 1024u * 1024u)

#define LLM_VAL_TOOL_TYPE_FN "function"
#define LLM_VAL_EMPTY_JSON   "{}"
#define LLM_VAL_EMPTY_STR    ""

typedef enum {
    LLM_KEY_MODEL = 0,
    LLM_KEY_TEMPERATURE,
    LLM_KEY_MAX_TOKENS,
    LLM_KEY_MESSAGES,
    LLM_KEY_ROLE,
    LLM_KEY_CONTENT,
    LLM_KEY_NAME,
    LLM_KEY_TOOL_CALL_ID,
    LLM_KEY_TOOL_CALLS,
    LLM_KEY_ID,
    LLM_KEY_TYPE,
    LLM_KEY_FUNCTION,
    LLM_KEY_ARGUMENTS,
    LLM_KEY_TOOLS,
    LLM_KEY_DESCRIPTION,
    LLM_KEY_PARAMETERS,
    LLM_KEY_USAGE,
    LLM_KEY_PROMPT_TOKENS,
    LLM_KEY_COMPLETION_TOKENS,
    LLM_KEY_TOTAL_TOKENS,
    LLM_KEY_ERROR,
    LLM_KEY_MESSAGE,
    LLM_KEY_CHOICES,
    LLM_KEY_FINISH_REASON,
    LLM_KEY_COUNT
} llm_json_key_t;

typedef struct {
    int    bad_arg;
    int    bad_is_tool;
    size_t bad_index;
} lib_llm_build_diag_t;

static const char *const k_llm_json_keys[LLM_KEY_COUNT] = {
    [LLM_KEY_MODEL]             = "model",
    [LLM_KEY_TEMPERATURE]       = "temperature",
    [LLM_KEY_MAX_TOKENS]        = "max_tokens",
    [LLM_KEY_MESSAGES]          = "messages",
    [LLM_KEY_ROLE]              = "role",
    [LLM_KEY_CONTENT]           = "content",
    [LLM_KEY_NAME]              = "name",
    [LLM_KEY_TOOL_CALL_ID]      = "tool_call_id",
    [LLM_KEY_TOOL_CALLS]        = "tool_calls",
    [LLM_KEY_ID]                = "id",
    [LLM_KEY_TYPE]              = "type",
    [LLM_KEY_FUNCTION]          = "function",
    [LLM_KEY_ARGUMENTS]         = "arguments",
    [LLM_KEY_TOOLS]             = "tools",
    [LLM_KEY_DESCRIPTION]       = "description",
    [LLM_KEY_PARAMETERS]        = "parameters",
    [LLM_KEY_USAGE]             = "usage",
    [LLM_KEY_PROMPT_TOKENS]     = "prompt_tokens",
    [LLM_KEY_COMPLETION_TOKENS] = "completion_tokens",
    [LLM_KEY_TOTAL_TOKENS]      = "total_tokens",
    [LLM_KEY_ERROR]             = "error",
    [LLM_KEY_MESSAGE]           = "message",
    [LLM_KEY_CHOICES]           = "choices",
    [LLM_KEY_FINISH_REASON]     = "finish_reason",
};

#define LLM_K(k) k_llm_json_keys[(k)]

static const char *const k_llm_wire_roles[] = {
    [LIB_LLM_ROLE_SYSTEM]    = "system",
    [LIB_LLM_ROLE_USER]      = "user",
    [LIB_LLM_ROLE_ASSISTANT] = "assistant",
    [LIB_LLM_ROLE_TOOL]      = "tool",
};

struct lib_llm_ctx {
    lib_llm_cfg_t cfg;
};

static const char *lib_llm_role_str(lib_llm_role_t role)
{
    switch (role) {
    case LIB_LLM_ROLE_SYSTEM:
    case LIB_LLM_ROLE_USER:
    case LIB_LLM_ROLE_ASSISTANT:
    case LIB_LLM_ROLE_TOOL:
        return k_llm_wire_roles[role];
    default:
        return NULL;
    }
}

static int lib_llm_has_non_ws(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;

    if (p == NULL) {
        return 0;
    }
    while (*p != '\0') {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            return 1;
        }
        p++;
    }
    return 0;
}

static int lib_llm_attach_obj(cJSON *parent, llm_json_key_t key, cJSON *child)
{
    if (lib_unlikely(parent == NULL || child == NULL ||
                     !cJSON_AddItemToObject(parent, LLM_K(key), child))) {
        cJSON_Delete(child);
        return 0;
    }
    return 1;
}

static int lib_llm_push_array(cJSON *arr, cJSON *item)
{
    if (lib_unlikely(arr == NULL || item == NULL || !cJSON_AddItemToArray(arr, item))) {
        cJSON_Delete(item);
        return 0;
    }
    return 1;
}

static cJSON *lib_llm_encode_call_item(const lib_llm_tool_call_t *tc)
{
    cJSON      *item = NULL;
    cJSON      *fn   = NULL;
    const char *args;

    if (lib_unlikely(tc == NULL || tc->id == NULL || tc->id[0] == '\0' ||
                     tc->name == NULL || tc->name[0] == '\0')) {
        return NULL;
    }

    item = cJSON_CreateObject();
    fn   = cJSON_CreateObject();
    if (lib_unlikely(item == NULL || fn == NULL)) {
        goto fail;
    }

    args = (tc->args_json != NULL && tc->args_json[0] != '\0')
               ? tc->args_json
               : LLM_VAL_EMPTY_JSON;

    if (!cJSON_AddStringToObject(item, LLM_K(LLM_KEY_ID), tc->id) ||
        !cJSON_AddStringToObject(item, LLM_K(LLM_KEY_TYPE), LLM_VAL_TOOL_TYPE_FN) ||
        !cJSON_AddStringToObject(fn, LLM_K(LLM_KEY_NAME), tc->name) ||
        !cJSON_AddStringToObject(fn, LLM_K(LLM_KEY_ARGUMENTS), args)) {
        goto fail;
    }

    /* Ownership of fn transfers to item on success. */
    if (!lib_llm_attach_obj(item, LLM_KEY_FUNCTION, fn)) {
        fn = NULL;
        goto fail;
    }
    return item;

fail:
    cJSON_Delete(fn);
    cJSON_Delete(item);
    return NULL;
}

static int lib_llm_encode_msg_content(cJSON *mobj, const lib_llm_msg_t *msg)
{
    if (msg->content != NULL) {
        return cJSON_AddStringToObject(mobj, LLM_K(LLM_KEY_CONTENT), msg->content) != NULL;
    }
    if (msg->role == LIB_LLM_ROLE_TOOL) {
        return cJSON_AddStringToObject(mobj, LLM_K(LLM_KEY_CONTENT), LLM_VAL_EMPTY_STR) != NULL;
    }
    if (msg->role == LIB_LLM_ROLE_ASSISTANT && msg->tool_count > 0u) {
        return cJSON_AddNullToObject(mobj, LLM_K(LLM_KEY_CONTENT)) != NULL;
    }
    return 1;
}

static int lib_llm_encode_msg_calls(cJSON *mobj, const lib_llm_msg_t *msg)
{
    cJSON *arr;
    size_t i;

    if (!(msg->role == LIB_LLM_ROLE_ASSISTANT && msg->tool_count > 0u)) {
        return 1;
    }
    if (lib_unlikely(msg->tool_calls == NULL)) {
        return 0;
    }

    arr = cJSON_CreateArray();
    if (lib_unlikely(arr == NULL)) {
        return 0;
    }

    for (i = 0; i < msg->tool_count; i++) {
        cJSON *call_obj = lib_llm_encode_call_item(&msg->tool_calls[i]);
        if (lib_unlikely(call_obj == NULL || !lib_llm_push_array(arr, call_obj))) {
            cJSON_Delete(arr);
            return 0;
        }
    }

    /* Ownership of arr transfers to mobj on success. */
    if (!lib_llm_attach_obj(mobj, LLM_KEY_TOOL_CALLS, arr)) {
        return 0;
    }
    return 1;
}

static cJSON *lib_llm_encode_msg(const lib_llm_msg_t *msg)
{
    cJSON      *mobj = NULL;
    const char *rstr;

    if (lib_unlikely(msg == NULL || (msg->tool_calls != NULL && msg->tool_count == 0u))) {
        return NULL;
    }

    rstr = lib_llm_role_str(msg->role);
    if (lib_unlikely(rstr == NULL)) {
        return NULL;
    }

    mobj = cJSON_CreateObject();
    if (lib_unlikely(mobj == NULL)) {
        return NULL;
    }

    if (!cJSON_AddStringToObject(mobj, LLM_K(LLM_KEY_ROLE), rstr) ||
        !lib_llm_encode_msg_content(mobj, msg)) {
        goto fail;
    }

    if (msg->name != NULL && msg->name[0] != '\0' &&
        !cJSON_AddStringToObject(mobj, LLM_K(LLM_KEY_NAME), msg->name)) {
        goto fail;
    }

    if (msg->role == LIB_LLM_ROLE_TOOL) {
        if (lib_unlikely(msg->tool_call_id == NULL || msg->tool_call_id[0] == '\0')) {
            goto fail;
        }
        if (!cJSON_AddStringToObject(mobj, LLM_K(LLM_KEY_TOOL_CALL_ID), msg->tool_call_id)) {
            goto fail;
        }
    }

    if (!lib_llm_encode_msg_calls(mobj, msg)) {
        goto fail;
    }

    return mobj;

fail:
    cJSON_Delete(mobj);
    return NULL;
}

static cJSON *lib_llm_parse_tool_schema(const char *schema_json)
{
    cJSON *schema;

    if (!lib_llm_has_non_ws(schema_json)) {
        return cJSON_CreateObject();
    }

    schema = cJSON_Parse(schema_json);
    if (lib_unlikely(schema == NULL || !cJSON_IsObject(schema))) {
        cJSON_Delete(schema);
        return NULL;
    }
    return schema;
}

static cJSON *lib_llm_encode_tool_def(const lib_llm_tool_def_t *tdef)
{
    cJSON *schema = NULL;
    cJSON *item   = NULL;
    cJSON *fn     = NULL;

    if (lib_unlikely(tdef == NULL || tdef->name == NULL || tdef->name[0] == '\0')) {
        return NULL;
    }

    schema = lib_llm_parse_tool_schema(tdef->schema_json);
    if (lib_unlikely(schema == NULL)) {
        return NULL;
    }

    item = cJSON_CreateObject();
    fn   = cJSON_CreateObject();
    if (lib_unlikely(item == NULL || fn == NULL)) {
        goto fail;
    }

    if (!cJSON_AddStringToObject(item, LLM_K(LLM_KEY_TYPE), LLM_VAL_TOOL_TYPE_FN) ||
        !cJSON_AddStringToObject(fn, LLM_K(LLM_KEY_NAME), tdef->name)) {
        goto fail;
    }

    if (tdef->description != NULL && tdef->description[0] != '\0' &&
        !cJSON_AddStringToObject(fn, LLM_K(LLM_KEY_DESCRIPTION), tdef->description)) {
        goto fail;
    }

    if (!lib_llm_attach_obj(fn, LLM_KEY_PARAMETERS, schema)) {
        schema = NULL;
        goto fail;
    }
    schema = NULL;

    if (!lib_llm_attach_obj(item, LLM_KEY_FUNCTION, fn)) {
        fn = NULL;
        goto fail;
    }
    return item;

fail:
    cJSON_Delete(schema);
    cJSON_Delete(fn);
    cJSON_Delete(item);
    return NULL;
}

static void lib_llm_mark_bad_arg(lib_llm_build_diag_t *diag, int is_tool, size_t idx)
{
    if (diag == NULL) {
        return;
    }
    diag->bad_arg     = 1;
    diag->bad_is_tool = is_tool;
    diag->bad_index   = idx;
}

static int lib_llm_add_gen_params(cJSON *root, const lib_llm_cfg_t *cfg)
{
    if (!cJSON_AddStringToObject(root, LLM_K(LLM_KEY_MODEL), cfg->model)) {
        return 0;
    }
    if (cfg->temperature >= 0.0 &&
        !cJSON_AddNumberToObject(root, LLM_K(LLM_KEY_TEMPERATURE), cfg->temperature)) {
        return 0;
    }
    if (cfg->max_tokens > 0 &&
        !cJSON_AddNumberToObject(root, LLM_K(LLM_KEY_MAX_TOKENS), cfg->max_tokens)) {
        return 0;
    }
    return 1;
}

static int lib_llm_add_tools_array(cJSON *root,
                                   const lib_llm_tool_def_t *tools,
                                   size_t tool_count,
                                   lib_llm_build_diag_t *diag)
{
    cJSON *tarr;
    size_t i;

    if (tools == NULL || tool_count == 0u) {
        return 1;
    }

    tarr = cJSON_CreateArray();
    if (lib_unlikely(tarr == NULL)) {
        return 0;
    }

    for (i = 0; i < tool_count; i++) {
        cJSON *tobj = lib_llm_encode_tool_def(&tools[i]);
        if (lib_unlikely(tobj == NULL)) {
            lib_llm_mark_bad_arg(diag, 1, i);
            cJSON_Delete(tarr);
            return 0;
        }
        if (lib_unlikely(!lib_llm_push_array(tarr, tobj))) {
            cJSON_Delete(tarr);
            return 0;
        }
    }

    if (lib_unlikely(!lib_llm_attach_obj(root, LLM_KEY_TOOLS, tarr))) {
        return 0;
    }
    return 1;
}

/**
 * Builds a JSON string for an LLM request based on the provided context, messages, and tools.
 * If any message or tool definition fails to encode, the function marks it as a bad argument
 * in the diag structure and returns NULL. The caller is responsible for freeing the returned string.
 */
static char *lib_llm_build_req_json(const lib_llm_ctx_t *ctx,
                                    const lib_llm_msg_t *msgs,
                                    size_t msg_count,
                                    const lib_llm_tool_def_t *tools,
                                    size_t tool_count,
                                    lib_llm_build_diag_t *diag)
{
    cJSON *root = NULL;
    cJSON *marr = NULL;
    char  *body = NULL;
    size_t i;

    if (diag != NULL) {
        diag->bad_arg     = 0;
        diag->bad_is_tool = 0;
        diag->bad_index   = (size_t)-1;
    }

    root = cJSON_CreateObject();
    marr = cJSON_CreateArray();
    if (lib_unlikely(root == NULL || marr == NULL)) {
        goto fail;
    }

    /**
     * Add the general parameters (model, temperature, max_tokens) to the root object.
     * If this fails, we cannot proceed with building the request JSON.
     */
    if (!lib_llm_add_gen_params(root, &ctx->cfg)) {
        goto fail;
    }

    /**
     * Add the messages array to the root object. 
     * Each message is encoded into a JSON object and pushed into the array.
     * If any message fails to encode, we mark it as a bad argument and abort the process. 
     * The messages array is then attached to the root object.
     * If this fails, we cannot proceed with building the request JSON.
     */
    for (i = 0; i < msg_count; i++) {
        cJSON *mobj = lib_llm_encode_msg(&msgs[i]);
        if (lib_unlikely(mobj == NULL)) {
            lib_llm_mark_bad_arg(diag, 0, i);
            goto fail;
        }
        if (lib_unlikely(!lib_llm_push_array(marr, mobj))) {
            goto fail;
        }
    }

    if (lib_unlikely(!lib_llm_attach_obj(root, LLM_KEY_MESSAGES, marr))) {
        marr = NULL;
        goto fail;
    }
    marr = NULL;

    /**
     * Add the tools array to the root object if any tools are provided.
     * Each tool definition is encoded into a JSON object and pushed into the array.
     * If any tool definition fails to encode, we mark it as a bad argument and abort the process. 
     * The tools array is then attached to the root object.
     * If this fails, we cannot proceed with building the request JSON.
     */
    if (lib_unlikely(!lib_llm_add_tools_array(root, tools, tool_count, diag))) {
        goto fail;
    }

    body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return body;

fail:
    cJSON_Delete(marr);
    cJSON_Delete(root);
    return NULL;
}

static void lib_llm_extract_http_err_detail(const char *body, char *out, size_t out_sz)
{
    cJSON       *root;
    const cJSON *err_obj;
    const cJSON *msg;

    if (out == NULL || out_sz == 0u) {
        return;
    }
    out[0] = '\0';
    if (body == NULL || body[0] == '\0') {
        return;
    }

    root = cJSON_Parse(body);
    if (root == NULL) {
        return;
    }

    err_obj = cJSON_GetObjectItemCaseSensitive(root, LLM_K(LLM_KEY_ERROR));
    if (cJSON_IsObject(err_obj)) {
        msg = cJSON_GetObjectItemCaseSensitive(err_obj, LLM_K(LLM_KEY_MESSAGE));
        if (cJSON_IsString(msg) && msg->valuestring != NULL && msg->valuestring[0] != '\0') {
            (void)snprintf(out, out_sz, ": %s", msg->valuestring);
        }
    }

    cJSON_Delete(root);
}

static char *lib_llm_parse_call_args(const cJSON *args_j, int *oom)
{
    if (cJSON_IsString(args_j) && args_j->valuestring != NULL) {
        return lib_strdup_ex(args_j->valuestring, oom);
    }
    if (cJSON_IsObject(args_j)) {
        char *raw_args = cJSON_PrintUnformatted(args_j);
        if (raw_args == NULL) {
            *oom = 1;
        }
        return raw_args;
    }
    return lib_strdup_ex(LLM_VAL_EMPTY_JSON, oom);
}

static int lib_llm_parse_single_call(const cJSON *item,
                                     size_t idx,
                                     lib_llm_tool_call_t *out_call)
{
    const cJSON *id_j;
    const cJSON *fn_j;
    const cJSON *name_j;
    const cJSON *args_j;
    const char  *id_str;
    int          oom = 0;

    if (lib_unlikely(!cJSON_IsObject(item))) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_PROTOCOL,
                         "tool_calls[%zu] is not an object", idx);
        return -1;
    }

    id_j   = cJSON_GetObjectItemCaseSensitive(item, LLM_K(LLM_KEY_ID));
    fn_j   = cJSON_GetObjectItemCaseSensitive(item, LLM_K(LLM_KEY_FUNCTION));
    name_j = cJSON_IsObject(fn_j)
                 ? cJSON_GetObjectItemCaseSensitive(fn_j, LLM_K(LLM_KEY_NAME))
                 : NULL;
    args_j = cJSON_IsObject(fn_j)
                 ? cJSON_GetObjectItemCaseSensitive(fn_j, LLM_K(LLM_KEY_ARGUMENTS))
                 : NULL;

    if (lib_unlikely(!cJSON_IsString(name_j) || name_j->valuestring == NULL ||
                     name_j->valuestring[0] == '\0')) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_NOT_FOUND,
                         "tool_calls[%zu] missing function.name", idx);
        return -1;
    }

    id_str = (cJSON_IsString(id_j) && id_j->valuestring != NULL)
                 ? id_j->valuestring
                 : LLM_VAL_EMPTY_STR;

    out_call->id        = lib_strdup_ex(id_str, &oom);
    out_call->name      = lib_strdup_ex(name_j->valuestring, &oom);
    out_call->args_json = lib_llm_parse_call_args(args_j, &oom);

    if (lib_unlikely(oom != 0)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_NOMEM,
                         "out of memory parsing tool_calls[%zu]", idx);
        return 1;
    }
    return 0;
}

static lib_llm_err_t lib_llm_parse_calls(lib_llm_ctx_t *ctx,
                                         const cJSON *calls_arr,
                                         lib_llm_res_t *out_res)
{
    (void)ctx;

    size_t               n;
    size_t               idx = 0;
    lib_llm_tool_call_t *list;
    const cJSON         *item;

    if (!cJSON_IsArray(calls_arr)) {
        return LIB_LLM_OK;
    }

    n = (size_t)cJSON_GetArraySize(calls_arr);
    if (n == 0u) {
        return LIB_LLM_OK;
    }

    list = (lib_llm_tool_call_t *)calloc(n, sizeof(*list));
    if (lib_unlikely(list == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_NOMEM,
                         "out of memory allocating tool_calls");
        return LIB_LLM_ERR_MEM;
    }

    cJSON_ArrayForEach(item, calls_arr) {
        int rc = lib_llm_parse_single_call(item, idx, &list[idx]);
        if (lib_unlikely(rc != 0)) {
            /* Include idx on OOM so partially allocated fields on idx are freed. */
            lib_llm_free_calls(list, (rc > 0) ? (idx + 1u) : idx);
            return (rc > 0) ? LIB_LLM_ERR_MEM : LIB_LLM_ERR_PROTO;
        }
        idx++;
    }

    out_res->tool_calls = list;
    out_res->tool_count = n;
    return LIB_LLM_OK;
}

static void lib_llm_parse_usage(const cJSON *root, lib_llm_usage_t *usage)
{
    const cJSON *u;
    const cJSON *p;
    const cJSON *c;
    const cJSON *t;

    u = cJSON_GetObjectItemCaseSensitive(root, LLM_K(LLM_KEY_USAGE));
    if (!cJSON_IsObject(u)) {
        return;
    }

    p = cJSON_GetObjectItemCaseSensitive(u, LLM_K(LLM_KEY_PROMPT_TOKENS));
    c = cJSON_GetObjectItemCaseSensitive(u, LLM_K(LLM_KEY_COMPLETION_TOKENS));
    t = cJSON_GetObjectItemCaseSensitive(u, LLM_K(LLM_KEY_TOTAL_TOKENS));

    if (cJSON_IsNumber(p)) {
        usage->prompt_tokens = (int64_t)p->valuedouble;
    }
    if (cJSON_IsNumber(c)) {
        usage->completion_tokens = (int64_t)c->valuedouble;
    }
    if (cJSON_IsNumber(t)) {
        usage->total_tokens = (int64_t)t->valuedouble;
    }
}

static int lib_llm_dup_optional_str(const cJSON *obj, llm_json_key_t key, char **out)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(obj, LLM_K(key));
    int          oom  = 0;

    if (!cJSON_IsString(item) || item->valuestring == NULL) {
        return 0;
    }
    *out = lib_strdup_ex(item->valuestring, &oom);
    return (oom != 0) ? -1 : 0;
}

static lib_llm_err_t lib_llm_parse_resp(lib_llm_ctx_t *ctx,
                                        const char *raw_body,
                                        lib_llm_res_t *out_res)
{
    cJSON        *root = NULL;
    const cJSON  *api_err;
    const cJSON  *choices;
    const cJSON  *first;
    const cJSON  *msg;
    const cJSON  *calls;
    const char   *fail_reason = NULL;
    lib_llm_err_t crc;

    root = cJSON_Parse(raw_body);
    if (lib_unlikely(root == NULL || !cJSON_IsObject(root))) {
        fail_reason = "invalid JSON in LLM response";
        goto fail_proto;
    }

    api_err = cJSON_GetObjectItemCaseSensitive(root, LLM_K(LLM_KEY_ERROR));
    if (cJSON_IsObject(api_err)) {
        const cJSON *emsg = cJSON_GetObjectItemCaseSensitive(api_err, LLM_K(LLM_KEY_MESSAGE));

        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_PROTOCOL, "LLM API error: %s",
                         (cJSON_IsString(emsg) && emsg->valuestring != NULL)
                             ? emsg->valuestring
                             : "unknown error");
        cJSON_Delete(root);
        return LIB_LLM_ERR_API;
    }

    lib_llm_parse_usage(root, &out_res->usage);

    choices = cJSON_GetObjectItemCaseSensitive(root, LLM_K(LLM_KEY_CHOICES));
    first   = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    if (lib_unlikely(!cJSON_IsObject(first))) {
        fail_reason = "LLM response missing choices[0]";
        goto fail_proto;
    }

    if (lib_unlikely(lib_llm_dup_optional_str(first, LLM_KEY_FINISH_REASON,
                                              &out_res->finish_reason) != 0)) {
        fail_reason = "out of memory parsing finish_reason";
        goto fail_nomem;
    }

    msg = cJSON_GetObjectItemCaseSensitive(first, LLM_K(LLM_KEY_MESSAGE));
    if (lib_unlikely(!cJSON_IsObject(msg))) {
        fail_reason = "LLM choice missing message object";
        goto fail_proto;
    }

    if (lib_unlikely(lib_llm_dup_optional_str(msg, LLM_KEY_CONTENT, &out_res->text) != 0)) {
        fail_reason = "out of memory copying message content";
        goto fail_nomem;
    }

    calls = cJSON_GetObjectItemCaseSensitive(msg, LLM_K(LLM_KEY_TOOL_CALLS));
    crc   = lib_llm_parse_calls(ctx, calls, out_res);
    if (lib_unlikely(crc != LIB_LLM_OK)) {
        cJSON_Delete(root);
        return crc;
    }

    out_res->raw_json = lib_strdup_ex(raw_body, NULL);
    cJSON_Delete(root);
    return LIB_LLM_OK;

fail_proto:
    cJSON_Delete(root);
    lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_PROTOCOL, "%s", fail_reason);
    return LIB_LLM_ERR_PROTO;

fail_nomem:
    cJSON_Delete(root);
    lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_NOMEM, "%s", fail_reason);
    return LIB_LLM_ERR_MEM;
}

static void lib_llm_cfg_reset(lib_llm_cfg_t *cfg)
{
    if (cfg == NULL) {
        return;
    }
    free((void *)(uintptr_t)cfg->endpoint);
    free((void *)(uintptr_t)cfg->model);
    free((void *)(uintptr_t)cfg->api_key);
    memset(cfg, 0, sizeof(*cfg));
}

static int lib_llm_cfg_init_owned(lib_llm_cfg_t *dst, const lib_llm_cfg_t *src)
{
    int oom = 0;

    memset(dst, 0, sizeof(*dst));

    dst->io          = src->io;
    dst->timeout_ms  = (src->timeout_ms > 0) ? src->timeout_ms : LIB_LLM_DEF_TIMEOUT_MS;
    dst->max_resp_sz = (src->max_resp_sz > 0u) ? src->max_resp_sz : LIB_LLM_DEF_MAX_RESP;
    dst->temperature = src->temperature;
    dst->max_tokens  = src->max_tokens;

    dst->endpoint = lib_strdup_ex(src->endpoint, &oom);
    dst->model    = lib_strdup_ex(src->model, &oom);
    if (src->api_key != NULL && src->api_key[0] != '\0') {
        dst->api_key = lib_strdup_ex(src->api_key, &oom);
    }

    if (oom != 0 || dst->endpoint == NULL || dst->model == NULL) {
        lib_llm_cfg_reset(dst);
        return -1;
    }
    return 0;
}

lib_llm_ctx_t *lib_llm_open(const lib_llm_cfg_t *cfg)
{
    lib_llm_ctx_t *ctx;

    if (lib_unlikely(cfg == NULL || cfg->io.post == NULL ||
                     cfg->endpoint == NULL || cfg->endpoint[0] == '\0' ||
                     cfg->model == NULL || cfg->model[0] == '\0')) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INVALID_ARG, "invalid lib_llm_cfg_t");
        return NULL;
    }

    ctx = (lib_llm_ctx_t *)calloc(1, sizeof(*ctx));
    if (lib_unlikely(ctx == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_NOMEM, "out of memory allocating lib_llm_ctx_t");
        return NULL;
    }

    if (lib_unlikely(lib_llm_cfg_init_owned(&ctx->cfg, cfg) != 0)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_NOMEM, "out of memory duplicating config strings");
        lib_llm_close(ctx);
        return NULL;
    }

    return ctx;
}

void lib_llm_close(lib_llm_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    lib_llm_cfg_reset(&ctx->cfg);
    free(ctx);
}

void lib_llm_free_calls(lib_llm_tool_call_t *calls, size_t count)
{
    size_t i;

    if (calls == NULL) {
        return;
    }

    for (i = 0; i < count; i++) {
        free(calls[i].id);
        free(calls[i].name);
        free(calls[i].args_json);
        calls[i].id = calls[i].name = calls[i].args_json = NULL;
    }
    free(calls);
}

void lib_llm_free_res(lib_llm_res_t *res)
{
    if (res == NULL) {
        return;
    }

    free(res->text);
    free(res->finish_reason);
    free(res->raw_json);
    lib_llm_free_calls(res->tool_calls, res->tool_count);
    memset(res, 0, sizeof(*res));
}

static lib_llm_err_t lib_llm_serialize_req(const lib_llm_ctx_t *ctx,
                                           const lib_llm_msg_t *msgs,
                                           size_t msg_count,
                                           const lib_llm_tool_def_t *tools,
                                           size_t tool_count,
                                           char **out_json)
{
    lib_llm_build_diag_t diag;
    char                *req_json;

    if (lib_unlikely(out_json == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INVALID_ARG, "out_json must not be NULL");
        return LIB_LLM_ERR_ARG;
    }

    *out_json = NULL;

    req_json = lib_llm_build_req_json(ctx, msgs, msg_count, tools, tool_count, &diag);
    if (lib_likely(req_json != NULL)) {
        *out_json = req_json;
        return LIB_LLM_OK;
    }

    if (diag.bad_arg) {
        if (diag.bad_is_tool) {
            lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INVALID_ARG,
                             "invalid tool definition at index %zu", diag.bad_index);
        } else {
            lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INVALID_ARG,
                             "invalid message at index %zu", diag.bad_index);
        }
        return LIB_LLM_ERR_ARG;
    }

    lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_NOMEM,
                     "out of memory serializing chat request");
    return LIB_LLM_ERR_MEM;
}

static lib_llm_err_t lib_llm_exec_http(lib_llm_ctx_t *ctx,
                                       const char *req_json,
                                       char **out_resp_body)
{
    size_t        resp_len    = 0u;
    int           http_status = 0;
    lib_llm_err_t irc;

    irc = ctx->cfg.io.post(ctx->cfg.io.ctx,
                           ctx->cfg.endpoint,
                           ctx->cfg.api_key,
                           req_json,
                           strlen(req_json),
                           ctx->cfg.timeout_ms,
                           ctx->cfg.max_resp_sz,
                           out_resp_body,
                           &resp_len,
                           &http_status);
    if (lib_unlikely(irc != LIB_LLM_OK)) {
        free(*out_resp_body);
        *out_resp_body = NULL;
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INTERNAL,
                         "transport failed for '%s': %s",
                         ctx->cfg.endpoint,
                         lib_llm_strerror(irc));
        return irc;
    }

    if (lib_unlikely(http_status < 200 || http_status >= 300)) {
        char detail[192];

        lib_llm_extract_http_err_detail(*out_resp_body, detail, sizeof(detail));
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_PROTOCOL,
                         "HTTP status %d from '%s'%s",
                         http_status, ctx->cfg.endpoint, detail);
        free(*out_resp_body);
        *out_resp_body = NULL;
        return LIB_LLM_ERR_HTTP;
    }

    return LIB_LLM_OK;
}

lib_llm_err_t lib_llm_chat(lib_llm_ctx_t *ctx,
                           const lib_llm_msg_t *msgs,
                           size_t msg_count,
                           const lib_llm_tool_def_t *tools,
                           size_t tool_count,
                           lib_llm_res_t *out_res)
{
    char         *req_json  = NULL;
    char         *resp_body = NULL;
    lib_llm_err_t rc;
    const char   *body;

    if (lib_unlikely(ctx == NULL || ctx->cfg.io.post == NULL ||
                     msgs == NULL || msg_count == 0u || out_res == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INVALID_ARG,
                         "invalid arguments to lib_llm_chat");
        return LIB_LLM_ERR_ARG;
    }

    if (lib_unlikely(tools == NULL && tool_count > 0u)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INVALID_ARG,
                         "tools is NULL but tool_count > 0");
        return LIB_LLM_ERR_ARG;
    }

    memset(out_res, 0, sizeof(*out_res));

    /**
     * Serialize the chat request into JSON.  If this fails, it is either due to an invalid argument
     * (e.g., a message with an invalid role) or an out-of-memory condition.  In either case, 
     * we return an error code and do not proceed to the HTTP request.
     */
    rc = lib_llm_serialize_req(ctx, msgs, msg_count, tools, tool_count, &req_json);
    if (lib_unlikely(rc != LIB_LLM_OK)) {
        return rc;
    }

    /**
     * Send the HTTP request to the LLM endpoint.  
     * If this fails, it could be due to a transport error,
     * an HTTP error status, or a timeout.  
     * We return the appropriate error code and do not proceed to parsing the response.
     */
    rc = lib_llm_exec_http(ctx, req_json, &resp_body);
    free(req_json);
    if (lib_unlikely(rc != LIB_LLM_OK)) {
        return rc;
    }

    body = (resp_body != NULL) ? resp_body : LLM_VAL_EMPTY_STR;
    rc   = lib_llm_parse_resp(ctx, body, out_res);
    free(resp_body);

    if (lib_unlikely(rc != LIB_LLM_OK)) {
        lib_llm_free_res(out_res);
    }
    return rc;
}

const char *lib_llm_strerror(lib_llm_err_t err)
{
    switch (err) {
    case LIB_LLM_OK:          return "ok";
    case LIB_LLM_ERR_ARG:     return "invalid argument";
    case LIB_LLM_ERR_MEM:     return "out of memory";
    case LIB_LLM_ERR_IO:      return "i/o error";
    case LIB_LLM_ERR_TIMEOUT: return "timed out";
    case LIB_LLM_ERR_PROTO:   return "protocol error";
    case LIB_LLM_ERR_HTTP:    return "http error";
    case LIB_LLM_ERR_API:     return "llm api error";
    default:                  return "unknown error";
    }
}