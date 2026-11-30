/**
 * Copyright (c) 2026 yanrbts
 *
 * Generic sandbox command execution implementation over popen.
 */

#include "lib_exec.h"
#include "lib_error.h"
#include "util.h"
#include "cJSON.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#define EXEC_DEF_TIMEOUT_S   90
#define EXEC_DEF_MAX_OUT_B   16384u
#define EXEC_HARD_MAX_OUT_B  (512u * 1024u)
#define EXEC_MAX_CMD_LEN     65536u
#define EXEC_MAX_ARGV_LEN    256u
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
 * Translate a raw wait/pclose status word into a normalized exit code.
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
 * Returned buffer contains the inner body (without outer surrounding quotes).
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
 * Append a single-quoted argument to a growable command buffer.
 */
static int exec_append_quoted_arg(char **buf, size_t *len, size_t *cap, const char *arg)
{
    char  *q    = NULL;
    size_t qlen = 0u;
    size_t need = 0u;

    if (buf == NULL || *buf == NULL || len == NULL || cap == NULL ||
        arg == NULL || arg[0] == '\0') {
        return -1;
    }

    q = exec_shell_quote_single(arg);
    if (q == NULL) {
        return -1;
    }
    qlen = strlen(q);

    /* space + '\'' + q + '\'' + '\0' */
    if (qlen > SIZE_MAX - *len - 5u) {
        free(q);
        return -1;
    }
    need = *len + qlen + 5u;

    if (need > *cap) {
        size_t next_cap = (*cap > 0u) ? *cap : 256u;
        char  *grown    = NULL;

        while (next_cap < need) {
            if (next_cap > SIZE_MAX / 2u) {
                next_cap = need;
                break;
            }
            next_cap *= 2u;
        }
        grown = (char *)realloc(*buf, next_cap);
        if (lib_unlikely(grown == NULL)) {
            free(q);
            return -1;
        }
        *buf = grown;
        *cap = next_cap;
    }

    if (*len > 0u) {
        (*buf)[(*len)++] = ' ';
    }
    (*buf)[(*len)++] = '\'';
    memcpy(*buf + *len, q, qlen);
    *len += qlen;
    (*buf)[(*len)++] = '\'';
    (*buf)[*len]     = '\0';

    free(q);
    return 0;
}

/**
 * Build the inner command string from structured argv (plus optional target) or raw cmd.
 */
static char *exec_resolve_inner_cmd(const lib_exec_req_t *req)
{
    int oom = 0;

    if (req == NULL) {
        return NULL;
    }

    if (req->argv != NULL && req->argv[0] != NULL && req->argv[0][0] != '\0') {
        size_t cap          = 256u;
        size_t len          = 0u;
        size_t i            = 0u;
        int    has_target   = 0;
        char  *buf          = (char *)malloc(cap);

        if (lib_unlikely(buf == NULL)) {
            return NULL;
        }
        buf[0] = '\0';

        for (i = 0u; req->argv[i] != NULL; i++) {
            if (i >= EXEC_MAX_ARGV_LEN || req->argv[i][0] == '\0') {
                free(buf);
                return NULL;
            }
            if (req->target != NULL && req->target[0] != '\0' &&
                strcmp(req->argv[i], req->target) == 0) {
                has_target = 1;
            }
            if (exec_append_quoted_arg(&buf, &len, &cap, req->argv[i]) != 0) {
                free(buf);
                return NULL;
            }
        }

        if (req->target != NULL && req->target[0] != '\0' && !has_target) {
            if (exec_append_quoted_arg(&buf, &len, &cap, req->target) != 0) {
                free(buf);
                return NULL;
            }
        }

        if (req->cmd != NULL && req->cmd[0] != '\0') {
            size_t cmd_len = strlen(req->cmd);
            size_t need    = 0u;
            if (cmd_len > EXEC_MAX_CMD_LEN || cmd_len > SIZE_MAX - len - 5u) {
                free(buf);
                return NULL;
            }
            need = len + cmd_len + 5u;
            if (need > cap) {
                char *tmp = (char *)realloc(buf, need);
                if (lib_unlikely(tmp == NULL)) {
                    free(buf);
                    return NULL;
                }
                buf = tmp;
                cap = need;
            }
            memcpy(buf + len, " && ", 4u);
            len += 4u;
            memcpy(buf + len, req->cmd, cmd_len + 1u);
            len += cmd_len;
        }

        return buf;
    }

    if (req->cmd != NULL && req->cmd[0] != '\0') {
        size_t clen = strlen(req->cmd);
        char  *dup  = NULL;

        if (clen > EXEC_MAX_CMD_LEN) {
            return NULL;
        }
        if (req->target != NULL && req->target[0] != '\0') {
            size_t tlen = strlen(req->target);
            size_t need = 0u;
            char  *joined = NULL;

            if (tlen > EXEC_MAX_CMD_LEN || clen > SIZE_MAX - tlen - 4u) {
                return NULL;
            }
            need = clen + tlen + 4u;
            joined = (char *)malloc(need);
            if (lib_unlikely(joined == NULL)) {
                return NULL;
            }
            (void)snprintf(joined, need, "%s %s", req->cmd, req->target);
            return joined;
        }

        dup = lib_strdup_ex(req->cmd, &oom);
        if (lib_unlikely(oom || dup == NULL)) {
            free(dup);
            return NULL;
        }
        return dup;
    }

    return NULL;
}

/**
 * Check whether a byte is part of a target/host/IP/CIDR/URL token.
 */
static int exec_is_token_char(unsigned char c)
{
    return isalnum(c) ||
           c == '_' || c == '.' || c == '-' ||
           c == '/' || c == ':' || c == '@';
}

/**
 * Match a single non-empty scope token against a candidate string under mode.
 */
static int exec_match_single_scope_item(const char            *candidate,
                                        const char            *scope_item,
                                        lib_exec_scope_mode_t  mode)
{
    size_t      item_len = 0u;
    const char *p        = NULL;

    if (candidate == NULL || candidate[0] == '\0' ||
        scope_item == NULL || scope_item[0] == '\0') {
        return 0;
    }

    item_len = strlen(scope_item);
    if (mode == LIB_EXEC_SCOPE_PREFIX) {
        if (strncmp(candidate, scope_item, item_len) != 0) {
            return 0;
        }
        return (candidate[item_len] == '\0' ||
                !exec_is_token_char((unsigned char)candidate[item_len])) ? 1 : 0;
    }

    p = candidate;
    while ((p = strstr(p, scope_item)) != NULL) {
        int  left_ok  = (p == candidate) || !exec_is_token_char((unsigned char)p[-1]);
        char after    = p[item_len];
        int  right_ok = (after == '\0') || !exec_is_token_char((unsigned char)after);

        if (left_ok && right_ok) {
            return 1;
        }
        p += item_len;
    }
    return 0;
}

/**
 * Check whether candidate matches at least one item in allowed_scope under mode.
 */
static int exec_candidate_in_scope(const char            *candidate,
                                   const char            *allowed_scope,
                                   lib_exec_scope_mode_t  mode)
{
    char  *copy    = NULL;
    char  *saveptr = NULL;
    char  *tok     = NULL;
    int    oom     = 0;
    int    ok      = 0;

    if (candidate == NULL || candidate[0] == '\0' ||
        allowed_scope == NULL || allowed_scope[0] == '\0') {
        return 0;
    }

    copy = lib_strdup_ex(allowed_scope, &oom);
    if (lib_unlikely(oom || copy == NULL)) {
        free(copy);
        return 0;
    }

    tok = strtok_r(copy, ",; \t\r\n", &saveptr);
    while (tok != NULL) {
        if (exec_match_single_scope_item(candidate, tok, mode)) {
            ok = 1;
            break;
        }
        tok = strtok_r(NULL, ",; \t\r\n", &saveptr);
    }

    free(copy);
    return ok;
}

/**
 * Validate structured target first when provided; otherwise validate resolved command.
 */
static int exec_scope_check(const lib_exec_ctx_t *ctx,
                            const lib_exec_req_t *req,
                            const char           *resolved_cmd,
                            lib_exec_scope_mode_t eff_mode)
{
    if (eff_mode == LIB_EXEC_SCOPE_NONE) {
        return 1;
    }
    if (ctx == NULL || ctx->allowed_scope == NULL || ctx->allowed_scope[0] == '\0') {
        return 0;
    }
    if (eff_mode != LIB_EXEC_SCOPE_CONTAINS && eff_mode != LIB_EXEC_SCOPE_PREFIX) {
        return 0;
    }

    if (req != NULL && req->target != NULL && req->target[0] != '\0') {
        if (!exec_candidate_in_scope(req->target, ctx->allowed_scope, eff_mode)) {
            return 0;
        }
        /* If a raw cmd was also supplied alongside target, ensure it stays within scope */
        if (req->cmd != NULL && req->cmd[0] != '\0') {
            return exec_candidate_in_scope(req->cmd, ctx->allowed_scope, LIB_EXEC_SCOPE_CONTAINS);
        }
        return 1;
    }

    return exec_candidate_in_scope(resolved_cmd, ctx->allowed_scope, eff_mode);
}

/**
 * Drain remaining unread bytes from a pipe stream so the child process does not block.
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
    int             oom = 0;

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

    ctx->container_id = lib_strdup_ex(cfg->container_id, &oom);
    if (lib_unlikely(oom || ctx->container_id == NULL)) {
        free(ctx->container_id);
        free(ctx);
        return NULL;
    }

    if (cfg->allowed_scope != NULL && cfg->allowed_scope[0] != '\0') {
        ctx->allowed_scope = lib_strdup_ex(cfg->allowed_scope, &oom);
        if (lib_unlikely(oom || ctx->allowed_scope == NULL)) {
            free(ctx->allowed_scope);
            free(ctx->container_id);
            free(ctx);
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
    int   oom  = 0;

    if (lib_unlikely(ctx == NULL)) {
        return LIB_EXEC_ERR_ARG;
    }
    if (lib_unlikely(mode != LIB_EXEC_SCOPE_NONE &&
                     mode != LIB_EXEC_SCOPE_CONTAINS &&
                     mode != LIB_EXEC_SCOPE_PREFIX)) {
        return LIB_EXEC_ERR_ARG;
    }
    if (allowed_scope != NULL && allowed_scope[0] != '\0') {
        copy = lib_strdup_ex(allowed_scope, &oom);
        if (lib_unlikely(oom || copy == NULL)) {
            free(copy);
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
    char                  *inner_cmd  = NULL;
    char                  *quoted_cmd = NULL;
    char                  *quoted_ctr = NULL;
    char                  *docker_cmd = NULL;
    char                  *buf        = NULL;
    size_t                 cap        = 0u;
    size_t                 used       = 0u;
    size_t                 max_bytes  = 0u;
    size_t                 cmd_q_len  = 0u;
    size_t                 ctr_q_len  = 0u;
    size_t                 need_sz    = 0u;
    int                    timeout_s  = 0;
    FILE                  *fp         = NULL;
    int                    raw_status = -1;

    if (lib_unlikely(ctx == NULL || req == NULL || out_res == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_INVALID_ARG,
                         "lib_exec_run received invalid arguments");
        return LIB_EXEC_ERR_ARG;
    }

    inner_cmd = exec_resolve_inner_cmd(req);
    if (lib_unlikely(inner_cmd == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_INVALID_ARG,
                         "lib_exec_run requires valid argv or cmd");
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

    if (!exec_scope_check(ctx, req, inner_cmd, eff_mode)) {
        free(inner_cmd);
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_STATE,
                         "sandbox command rejected by scope check");
        return LIB_EXEC_ERR_SCOPE;
    }

    lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_OK,
                     "[ target=%s cmd=%s: timeout=%d, max_output=%zu ]",
                     req->target ? req->target : "-",
                     inner_cmd, req->timeout_s, req->max_output_bytes);

    timeout_s = (req->timeout_s > 0) ? req->timeout_s : ctx->default_timeout_s;
    max_bytes = (req->max_output_bytes > 0u) ? req->max_output_bytes : ctx->default_max_out;
    if (max_bytes > ctx->hard_max_out) {
        max_bytes = ctx->hard_max_out;
    }

    quoted_cmd = exec_shell_quote_single(inner_cmd);
    quoted_ctr = exec_shell_quote_single(ctx->container_id);
    free(inner_cmd);
    inner_cmd = NULL;

    if (lib_unlikely(quoted_cmd == NULL || quoted_ctr == NULL)) {
        free(quoted_cmd);
        free(quoted_ctr);
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to shell-quote sandbox command");
        return LIB_EXEC_ERR_MEM;
    }

    cmd_q_len = strlen(quoted_cmd);
    ctr_q_len = strlen(quoted_ctr);
    if (lib_unlikely(cmd_q_len > SIZE_MAX - ctr_q_len - 128u)) {
        free(quoted_cmd);
        free(quoted_ctr);
        return LIB_EXEC_ERR_MEM;
    }
    need_sz = cmd_q_len + ctr_q_len + 128u;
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
                if (new_cap > SIZE_MAX / 2u) {
                    new_cap = max_bytes + 1u;
                    break;
                }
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

static void exec_free_argv(char **argv)
{
    size_t i = 0u;

    if (argv == NULL) {
        return;
    }
    for (i = 0u; argv[i] != NULL; i++) {
        free(argv[i]);
    }
    free(argv);
}

static char **exec_parse_argv_json(const cJSON *root, int *out_err)
{
    const cJSON *jargv = NULL;
    size_t       n     = 0u;
    size_t       cnt   = 0u;
    size_t       i     = 0u;
    char       **arr   = NULL;

    if (out_err != NULL) {
        *out_err = 0;
    }
    if (!cJSON_IsObject(root)) {
        return NULL;
    }
    jargv = cJSON_GetObjectItemCaseSensitive(root, "argv");
    if (jargv == NULL || cJSON_IsNull(jargv)) {
        return NULL;
    }
    if (!cJSON_IsArray(jargv)) {
        if (out_err != NULL) {
            *out_err = -1;
        }
        return NULL;
    }

    n = (size_t)cJSON_GetArraySize(jargv);
    if (n == 0u || n > EXEC_MAX_ARGV_LEN) {
        if (out_err != NULL) {
            *out_err = -1;
        }
        return NULL;
    }

    arr = (char **)calloc(n + 1u, sizeof(char *));
    if (lib_unlikely(arr == NULL)) {
        if (out_err != NULL) {
            *out_err = -2;
        }
        return NULL;
    }

    for (i = 0u; i < n; i++) {
        const cJSON *item = cJSON_GetArrayItem(jargv, (int)i);
        int          oom  = 0;

        if (!cJSON_IsString(item) || item->valuestring == NULL || item->valuestring[0] == '\0') {
            exec_free_argv(arr);
            if (out_err != NULL) {
                *out_err = -1;
            }
            return NULL;
        }
        arr[cnt] = lib_strdup_ex(item->valuestring, &oom);
        if (lib_unlikely(oom || arr[cnt] == NULL)) {
            free(arr[cnt]);
            arr[cnt] = NULL;
            exec_free_argv(arr);
            if (out_err != NULL) {
                *out_err = -2;
            }
            return NULL;
        }
        cnt++;
    }
    arr[cnt] = NULL;
    return arr;
}

static char *exec_build_json_payload(cJSON *obj, const char *fallback, int *out_oom)
{
    char *raw = NULL;
    char *dup = NULL;

    if (out_oom != NULL) {
        *out_oom = 0;
    }
    if (obj != NULL) {
        raw = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
    }
    if (raw != NULL) {
        dup = lib_strdup_ex(raw, out_oom);
        free(raw);
        return dup;
    }
    return lib_strdup_ex(fallback != NULL ? fallback : "{}", out_oom);
}

lib_tool_err_t lib_exec_tool_sandbox_exec(const lib_tool_call_t *call,
                                          void                  *tool_ctx,
                                          lib_tool_res_t        *out_res)
{
    lib_exec_ctx_t *exec_ctx      = (lib_exec_ctx_t *)tool_ctx;
    cJSON          *root          = NULL;
    cJSON          *jcmd          = NULL;
    cJSON          *jtarget       = NULL;
    cJSON          *jtimeout      = NULL;
    cJSON          *joverride     = NULL;
    const char     *cmd           = NULL;
    const char     *target        = NULL;
    char          **argv_dyn      = NULL;
    int             argv_err      = 0;
    lib_exec_req_t  req;
    lib_exec_res_t  eres;
    lib_exec_err_t  erc           = LIB_EXEC_OK;
    cJSON          *wrap          = NULL;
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
    if (lib_unlikely(!cJSON_IsObject(root))) {
        if (root != NULL) {
            cJSON_Delete(root);
        }
        payload = lib_strdup_ex("{\"error\":\"invalid JSON object arguments\"}", &oom);
        if (lib_unlikely(oom || payload == NULL)) {
            free(payload);
            return LIB_TOOL_ERR_MEM;
        }
        out_res->content  = payload;
        out_res->is_error = 1;
        return LIB_TOOL_OK;
    }

    jcmd     = cJSON_GetObjectItemCaseSensitive(root, "cmd");
    jtarget  = cJSON_GetObjectItemCaseSensitive(root, "target");
    jtimeout = cJSON_GetObjectItemCaseSensitive(root, "timeout_s");
    joverride = cJSON_GetObjectItemCaseSensitive(root, "override_scope");

    argv_dyn = exec_parse_argv_json(root, &argv_err);
    if (lib_unlikely(argv_err == -2)) {
        cJSON_Delete(root);
        return LIB_TOOL_ERR_MEM;
    }
    if (lib_unlikely(argv_err < 0)) {
        cJSON_Delete(root);
        payload = lib_strdup_ex("{\"error\":\"invalid 'argv' array\"}", &oom);
        if (lib_unlikely(oom || payload == NULL)) {
            free(payload);
            return LIB_TOOL_ERR_MEM;
        }
        out_res->content  = payload;
        out_res->is_error = 1;
        return LIB_TOOL_OK;
    }

    cmd = (cJSON_IsString(jcmd) && jcmd->valuestring != NULL &&
           jcmd->valuestring[0] != '\0') ? jcmd->valuestring : NULL;
    target = (cJSON_IsString(jtarget) && jtarget->valuestring != NULL &&
              jtarget->valuestring[0] != '\0') ? jtarget->valuestring : NULL;

    if (lib_unlikely(cmd == NULL && argv_dyn == NULL)) {
        cJSON_Delete(root);
        payload = lib_strdup_ex("{\"error\":\"missing non-empty 'argv' or 'cmd'\"}", &oom);
        if (lib_unlikely(oom || payload == NULL)) {
            free(payload);
            return LIB_TOOL_ERR_MEM;
        }
        out_res->content  = payload;
        out_res->is_error = 1;
        return LIB_TOOL_OK;
    }

    memset(&req, 0, sizeof(req));
    memset(&eres, 0, sizeof(eres));
    req.target         = target;
    req.argv           = (const char *const *)argv_dyn;
    req.cmd            = cmd;
    req.override_scope = -1;

    if (cJSON_IsNumber(jtimeout)) {
        req.timeout_s = jtimeout->valueint;
    }
    if (cJSON_IsNumber(joverride)) {
        req.override_scope = joverride->valueint;
    }

    erc = lib_exec_run(exec_ctx, &req, &eres);
    exec_free_argv(argv_dyn);
    cJSON_Delete(root);

    if (erc == LIB_EXEC_ERR_SCOPE) {
        cJSON *den = cJSON_CreateObject();
        if (den != NULL) {
            cJSON_AddStringToObject(den, "error", "command outside allowed scope");
            cJSON_AddStringToObject(den, "scope",
                                    exec_ctx->allowed_scope ? exec_ctx->allowed_scope : "");
        }
        payload = exec_build_json_payload(den,
                                          "{\"error\":\"command outside allowed scope\"}",
                                          &oom);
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
    }

    payload = exec_build_json_payload(wrap, eres.output ? eres.output : "", &oom);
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