/**
 * Copyright (c) 2026 yanrbts
 *
 * Generic sandbox command execution implementation over popen.
 */

#include "lib_exec.h"
#include "lib_error.h"
#include "util.h"
#include "cJSON.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#define EXEC_DEF_TIMEOUT_S   90
#define EXEC_DEF_MAX_OUT_B   16384u
#define EXEC_HARD_MAX_OUT_B  (512u * 1024u)
#define EXEC_MAX_CMD_LEN     65536u
#define EXEC_READ_CHUNK_B    1024u

/**
 * Internal state for a sandbox command executor instance.
 */
struct lib_exec_ctx {
    char                  *container_id;      /* Owned copy of target container identifier */
    char                  *allowed_scope;     /* Owned copy of target scope string (optional) */
    lib_exec_scope_mode_t  scope_mode;        /* Default scope matching policy */
    int                    default_timeout_s; /* Default command timeout in seconds */
    size_t                 default_max_out;   /* Default output capture limit in bytes */
    size_t                 hard_max_out;      /* Hard output capture ceiling in bytes */
};

/**
 * Duplicate a NUL-terminated string using lib_strdup_ex with strict OOM handling.
 *
 * @param[in] src  Source string to duplicate (may be NULL).
 * @return         Heap-allocated copy on success, or NULL if src is NULL or allocation fails.
 */
static char *exec_strdup_safe(const char *src)
{
    int   oom = 0;
    char *dup = NULL;

    if (src == NULL) {
        return NULL;
    }
    dup = lib_strdup_ex(src, &oom);
    if (lib_unlikely(oom || dup == NULL)) {
        free(dup);
        return NULL;
    }
    return dup;
}

/**
 * Translate a raw wait/pclose status word into a normalized exit code.
 *
 * @param[in] raw_status  Raw status integer returned by pclose()/waitpid().
 * @return                Normal exit status, 128 plus terminating signal, or -1 on error.
 */
static int exec_decode_wait_status(int raw_status)
{
    if (raw_status < 0) {
        return -1;
    }
    if (WIFEXITED(raw_status)) {
        return WEXITSTATUS(raw_status);
    }
    if (WIFSIGNALED(raw_status)) {
        return 128 + WTERMSIG(raw_status);
    }
    return -1;
}

/**
 * Close a popen() stream while retrying automatically if interrupted by EINTR.
 *
 * @param[in] fp  Pipe stream opened by popen() (may be NULL).
 * @return        Raw wait status from pclose(), or -1 if fp is NULL.
 */
static int exec_pclose_eintr(FILE *fp)
{
    int status = -1;

    if (fp == NULL) {
        return -1;
    }
    do {
        errno  = 0;
        status = pclose(fp);
    } while (status < 0 && errno == EINTR);
    return status;
}

/**
 * Escape a string for safe inclusion inside single quotes in a POSIX shell command.
 *
 * @param[in] raw  Non-empty input string up to EXEC_MAX_CMD_LEN bytes.
 * @return         Heap-allocated single-quote-escaped string, or NULL on invalid input/OOM.
 */
static char *exec_shell_quote_single(const char *raw)
{
    size_t in_len  = 0u;
    size_t out_cap = 1u;
    size_t i       = 0u;
    size_t j       = 0u;
    char  *out     = NULL;

    if (raw == NULL) {
        return NULL;
    }
    in_len = strlen(raw);
    if (in_len == 0u || in_len > EXEC_MAX_CMD_LEN) {
        return NULL;
    }

    for (i = 0u; i < in_len; i++) {
        size_t add = (raw[i] == '\'') ? 4u : 1u;
        if (out_cap > SIZE_MAX - add) {
            return NULL;
        }
        out_cap += add;
    }

    out = (char *)malloc(out_cap);
    if (lib_unlikely(out == NULL)) {
        return NULL;
    }

    for (i = 0u; i < in_len; i++) {
        if (raw[i] == '\'') {
            memcpy(&out[j], "'\\''", 4u);
            j += 4u;
        } else {
            out[j++] = raw[i];
        }
    }
    out[j] = '\0';
    return out;
}

/**
 * Check whether a byte is an identifier/hostname/IP token character for boundary checks.
 *
 * @param[in] c  Unsigned character value to test.
 * @return       Non-zero if c is alphanumeric, '_', or '.'; zero otherwise.
 */
static int exec_is_token_char(unsigned char c)
{
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') ||
           c == '_' || c == '.';
}

/**
 * Validate a command string against an allowed target scope under the chosen mode.
 *
 * @param[in] cmd    Command string to validate.
 * @param[in] scope  Authorized target/scope token.
 * @param[in] mode   Scope matching rule to enforce.
 * @return           1 if permitted under mode, 0 if rejected or missing required input.
 */
static int exec_scope_match(const char            *cmd,
                            const char            *scope,
                            lib_exec_scope_mode_t  mode)
{
    size_t      scope_len = 0u;
    const char *p         = NULL;

    if (mode == LIB_EXEC_SCOPE_NONE) {
        return 1;
    }
    if (cmd == NULL || cmd[0] == '\0' || scope == NULL || scope[0] == '\0') {
        return 0;
    }

    scope_len = strlen(scope);
    if (mode == LIB_EXEC_SCOPE_PREFIX) {
        if (strncmp(cmd, scope, scope_len) != 0) {
            return 0;
        }
        return (cmd[scope_len] == '\0' || !exec_is_token_char((unsigned char)cmd[scope_len])) ? 1 : 0;
    }

    p = cmd;
    while ((p = strstr(p, scope)) != NULL) {
        int  left_ok  = (p == cmd) || !exec_is_token_char((unsigned char)p[-1]);
        char after    = p[scope_len];
        int  right_ok = (after == '\0') || !exec_is_token_char((unsigned char)after);

        if (left_ok && right_ok) {
            return 1;
        }
        p += scope_len;
    }
    return 0;
}

/**
 * Drain remaining unread bytes from a pipe stream so the child process does not block.
 *
 * @param[in] fp  Open pipe stream to drain until EOF or unrecoverable error.
 */
static void exec_drain_pipe(FILE *fp)
{
    char   sink[EXEC_READ_CHUNK_B];
    size_t n = 0u;

    if (fp == NULL) {
        return;
    }
    for (;;) {
        n = fread(sink, 1u, sizeof(sink), fp);
        if (n > 0u) {
            continue;
        }
        if (ferror(fp) && errno == EINTR) {
            clearerr(fp);
            continue;
        }
        break;
    }
}

lib_exec_ctx_t *lib_exec_new(const lib_exec_cfg_t *cfg)
{
    lib_exec_ctx_t *ctx = NULL;

    if (lib_unlikely(cfg == NULL || cfg->container_id == NULL || cfg->container_id[0] == '\0')) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_INVALID_ARG,
                         "lib_exec_new requires non-empty container_id");
        return NULL;
    }

    ctx = (lib_exec_ctx_t *)calloc(1u, sizeof(*ctx));
    if (lib_unlikely(ctx == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to allocate lib_exec_ctx_t");
        return NULL;
    }

    ctx->container_id = exec_strdup_safe(cfg->container_id);
    if (lib_unlikely(ctx->container_id == NULL)) {
        lib_exec_free(ctx);
        return NULL;
    }

    if (cfg->allowed_scope != NULL && cfg->allowed_scope[0] != '\0') {
        ctx->allowed_scope = exec_strdup_safe(cfg->allowed_scope);
        if (lib_unlikely(ctx->allowed_scope == NULL)) {
            lib_exec_free(ctx);
            return NULL;
        }
    }

    ctx->scope_mode        = cfg->scope_mode;
    ctx->default_timeout_s = (cfg->default_timeout_s > 0)
                                 ? cfg->default_timeout_s
                                 : EXEC_DEF_TIMEOUT_S;
    ctx->hard_max_out      = (cfg->hard_max_out > 0u)
                                 ? cfg->hard_max_out
                                 : EXEC_HARD_MAX_OUT_B;
    ctx->default_max_out   = (cfg->default_max_out > 0u)
                                 ? cfg->default_max_out
                                 : EXEC_DEF_MAX_OUT_B;
    if (ctx->default_max_out > ctx->hard_max_out) {
        ctx->default_max_out = ctx->hard_max_out;
    }

    return ctx;
}

void lib_exec_free(lib_exec_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    free(ctx->container_id);
    free(ctx->allowed_scope);
    free(ctx);
}

lib_exec_err_t lib_exec_set_scope(lib_exec_ctx_t       *ctx,
                                  const char           *allowed_scope,
                                  lib_exec_scope_mode_t mode)
{
    char *copy = NULL;

    if (lib_unlikely(ctx == NULL)) {
        return LIB_EXEC_ERR_ARG;
    }
    if (allowed_scope != NULL && allowed_scope[0] != '\0') {
        copy = exec_strdup_safe(allowed_scope);
        if (lib_unlikely(copy == NULL)) {
            return LIB_EXEC_ERR_MEM;
        }
    }
    free(ctx->allowed_scope);
    ctx->allowed_scope = copy;
    ctx->scope_mode    = mode;
    return LIB_EXEC_OK;
}

void lib_exec_res_reset(lib_exec_res_t *res)
{
    if (res == NULL) {
        return;
    }
    free(res->output);
    memset(res, 0, sizeof(*res));
    res->exit_code = -1;
}

lib_exec_err_t lib_exec_run(lib_exec_ctx_t       *ctx,
                            const lib_exec_req_t *req,
                            lib_exec_res_t       *out_res)
{
    lib_exec_scope_mode_t  eff_mode   = LIB_EXEC_SCOPE_NONE;
    char                  *quoted_cmd = NULL;
    char                  *quoted_ctr = NULL;
    char                  *docker_cmd = NULL;
    char                  *buf        = NULL;
    size_t                 cap        = 0u;
    size_t                 used       = 0u;
    size_t                 max_bytes  = 0u;
    size_t                 need_sz    = 0u;
    int                    timeout_s  = 0;
    FILE                  *fp         = NULL;
    int                    raw_status = -1;

    if (lib_unlikely(ctx == NULL || req == NULL || out_res == NULL ||
                     req->cmd == NULL || req->cmd[0] == '\0')) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_INVALID_ARG,
                         "lib_exec_run received invalid arguments");
        return LIB_EXEC_ERR_ARG;
    }

    memset(out_res, 0, sizeof(*out_res));
    out_res->exit_code = -1;

    if (req->override_scope == 0) {
        eff_mode = LIB_EXEC_SCOPE_NONE;
    } else if (req->override_scope > 0) {
        eff_mode = (ctx->scope_mode != LIB_EXEC_SCOPE_NONE)
                       ? ctx->scope_mode
                       : LIB_EXEC_SCOPE_CONTAINS;
    } else {
        eff_mode = ctx->scope_mode;
    }

    if (!exec_scope_match(req->cmd, ctx->allowed_scope, eff_mode)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_STATE,
                         "sandbox command rejected by scope check");
        return LIB_EXEC_ERR_SCOPE;
    }

    timeout_s = (req->timeout_s > 0) ? req->timeout_s : ctx->default_timeout_s;
    max_bytes = (req->max_output_bytes > 0u) ? req->max_output_bytes : ctx->default_max_out;
    if (max_bytes > ctx->hard_max_out) {
        max_bytes = ctx->hard_max_out;
    }

    quoted_cmd = exec_shell_quote_single(req->cmd);
    quoted_ctr = exec_shell_quote_single(ctx->container_id);
    if (lib_unlikely(quoted_cmd == NULL || quoted_ctr == NULL)) {
        free(quoted_cmd);
        free(quoted_ctr);
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to shell-quote sandbox command");
        return LIB_EXEC_ERR_MEM;
    }

    need_sz = strlen(quoted_cmd) + strlen(quoted_ctr) + 128u;
    docker_cmd = (char *)malloc(need_sz);
    if (lib_unlikely(docker_cmd == NULL)) {
        free(quoted_cmd);
        free(quoted_ctr);
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to allocate docker exec command buffer");
        return LIB_EXEC_ERR_MEM;
    }
    (void)snprintf(docker_cmd, need_sz,
                   "timeout -k 5 %d docker exec '%s' /bin/sh -c '%s' 2>&1",
                   timeout_s,
                   quoted_ctr,
                   quoted_cmd);
    free(quoted_cmd);
    free(quoted_ctr);

    cap = (max_bytes < EXEC_READ_CHUNK_B * 2u) ? (max_bytes + 1u) : (EXEC_READ_CHUNK_B * 2u);
    buf = (char *)malloc(cap);
    if (lib_unlikely(buf == NULL)) {
        free(docker_cmd);
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to allocate output buffer");
        return LIB_EXEC_ERR_MEM;
    }
    buf[0] = '\0';

    fp = popen(docker_cmd, "r");
    free(docker_cmd);
    if (lib_unlikely(fp == NULL)) {
        free(buf);
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_IO,
                         "popen failed while invoking docker exec");
        return LIB_EXEC_ERR_SPAWN;
    }

    while (!feof(fp)) {
        char   chunk[EXEC_READ_CHUNK_B];
        size_t n = fread(chunk, 1u, sizeof(chunk), fp);

        if (n == 0u) {
            if (ferror(fp) && errno == EINTR) {
                clearerr(fp);
                continue;
            }
            break;
        }

        if (used >= max_bytes) {
            out_res->truncated = 1;
            exec_drain_pipe(fp);
            break;
        }

        if (used + n > max_bytes) {
            n = max_bytes - used;
            out_res->truncated = 1;
        }

        if (used + n + 1u > cap) {
            size_t new_cap = cap * 2u;
            char  *grown   = NULL;

            while (new_cap < used + n + 1u) {
                new_cap *= 2u;
            }
            if (new_cap > max_bytes + 1u) {
                new_cap = max_bytes + 1u;
            }
            grown = (char *)realloc(buf, new_cap);
            if (lib_unlikely(grown == NULL)) {
                out_res->truncated = 1;
                exec_drain_pipe(fp);
                break;
            }
            buf = grown;
            cap = new_cap;
        }

        memcpy(buf + used, chunk, n);
        used += n;
        buf[used] = '\0';

        if (out_res->truncated) {
            exec_drain_pipe(fp);
            break;
        }
    }

    raw_status = exec_pclose_eintr(fp);
    out_res->output     = buf;
    out_res->output_len = used;
    out_res->exit_code  = exec_decode_wait_status(raw_status);
    out_res->timed_out  = (out_res->exit_code == 124) ? 1 : 0;
    return LIB_EXEC_OK;
}

lib_tool_err_t lib_exec_tool_sandbox_exec(const lib_tool_call_t *call,
                                          void                  *tool_ctx,
                                          lib_tool_res_t        *out_res)
{
    lib_exec_ctx_t *exec_ctx      = (lib_exec_ctx_t *)tool_ctx;
    cJSON          *root          = NULL;
    cJSON          *jcmd          = NULL;
    const char     *cmd           = NULL;
    lib_exec_req_t  req;
    lib_exec_res_t  eres;
    lib_exec_err_t  erc           = LIB_EXEC_OK;
    cJSON          *wrap          = NULL;
    char           *json_str      = NULL;
    char           *payload       = NULL;
    int             oom           = 0;
    int             cmd_exit_code = -1;

    if (exec_ctx == NULL && call != NULL) {
        exec_ctx = (lib_exec_ctx_t *)call->user_ctx;
    }
    if (lib_unlikely(call == NULL || out_res == NULL || exec_ctx == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_INVALID_ARG,
                         "sandbox_exec received NULL call, out_res, or exec_ctx");
        return LIB_TOOL_ERR_ARG;
    }

    root = cJSON_Parse(call->args_json != NULL ? call->args_json : "{}");
    jcmd = cJSON_IsObject(root) ? cJSON_GetObjectItemCaseSensitive(root, "cmd") : NULL;
    if (lib_unlikely(!cJSON_IsString(jcmd) || jcmd->valuestring == NULL ||
                     jcmd->valuestring[0] == '\0')) {
        if (root != NULL) {
            cJSON_Delete(root);
        }
        payload = lib_strdup_ex("{\"error\":\"missing non-empty 'cmd' string\"}", &oom);
        if (lib_unlikely(oom || payload == NULL)) {
            free(payload);
            return LIB_TOOL_ERR_MEM;
        }
        out_res->content  = payload;
        out_res->is_error = 1;
        return LIB_TOOL_OK;
    }
    cmd = jcmd->valuestring;

    memset(&req, 0, sizeof(req));
    memset(&eres, 0, sizeof(eres));
    req.cmd            = cmd;
    req.override_scope = -1;

    erc = lib_exec_run(exec_ctx, &req, &eres);
    cJSON_Delete(root);

    if (erc == LIB_EXEC_ERR_SCOPE) {
        const char *scope_hint = exec_ctx->allowed_scope ? exec_ctx->allowed_scope : "";
        char        err_buf[512];

        (void)snprintf(err_buf, sizeof(err_buf),
                       "{\"error\":\"command outside allowed scope\",\"scope\":\"%s\"}",
                       scope_hint);
        payload = lib_strdup_ex(err_buf, &oom);
        if (lib_unlikely(oom || payload == NULL)) {
            free(payload);
            return LIB_TOOL_ERR_MEM;
        }
        out_res->content  = payload;
        out_res->is_error = 1;
        return LIB_TOOL_OK;
    }

    if (lib_unlikely(erc != LIB_EXEC_OK)) {
        lib_exec_res_reset(&eres);
        return LIB_TOOL_ERR_EXEC;
    }

    wrap = cJSON_CreateObject();
    if (wrap != NULL) {
        cJSON_AddNumberToObject(wrap, "exit_code", eres.exit_code);
        cJSON_AddBoolToObject(wrap, "timed_out", eres.timed_out);
        cJSON_AddBoolToObject(wrap, "truncated", eres.truncated);
        cJSON_AddStringToObject(wrap, "output", eres.output ? eres.output : "");
        json_str = cJSON_PrintUnformatted(wrap);
        cJSON_Delete(wrap);
    }

    if (json_str != NULL) {
        payload = lib_strdup_ex(json_str, &oom);
        free(json_str);
    } else {
        payload = lib_strdup_ex(eres.output ? eres.output : "", &oom);
    }

    cmd_exit_code = eres.exit_code;
    lib_exec_res_reset(&eres);

    if (lib_unlikely(oom || payload == NULL)) {
        free(payload);
        return LIB_TOOL_ERR_MEM;
    }

    out_res->content  = payload;
    out_res->is_error = (cmd_exit_code == 0) ? 0 : 1;
    return LIB_TOOL_OK;
}