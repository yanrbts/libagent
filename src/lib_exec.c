/**
 * Copyright (c) 2026 yanrbts
 *
 * Generic sandbox command execution implementation over popen.
 */

#include "lib_exec.h"
#include "lib_error.h"
#include "log.h"
#include "util.h"
#include "cJSON.h"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <unistd.h>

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

    /**
     * Count the number of single quotes in the input string to determine the
     * required output buffer size. Each single quote is replaced with the
     * sequence '\'' which is 4 characters long. The output buffer must also
     * include space for the NUL terminator.
     */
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
 * Ensure `buf` has capacity for at least `needed` bytes (including NUL terminator),
 * optionally clamped to `max_cap` (0 means unbounded up to SIZE_MAX).
 *
 * @param[in,out] buf      Heap buffer pointer to grow if needed.
 * @param[in,out] cap      Current allocated capacity in bytes.
 * @param[in]     needed   Minimum total bytes required including NUL.
 * @param[in]     max_cap  Optional upper bound on allocated capacity (0 for none).
 * @return                 0 on success, -1 on invalid args, overflow, or OOM.
 */
static int exec_buf_reserve(char **buf, size_t *cap, size_t needed, size_t max_cap)
{
    size_t next_cap = 0u;
    size_t limit    = 0u;
    char  *grown    = NULL;

    if (buf == NULL || *buf == NULL || cap == NULL) {
        return -1;
    }

    limit = (max_cap > 0u) ? max_cap : SIZE_MAX;
    if (needed > limit) {
        return -1;
    }

    if (needed <= *cap) {
        return 0;
    }

    /* Double capacity geometrically to avoid O(n^2) reallocations on many args */
    next_cap = (*cap > 0u) ? *cap : 256u;
    while (next_cap < needed) {
        if (next_cap > SIZE_MAX / 2u) {
            next_cap = needed;
            break;
        }
        next_cap *= 2u;
    }

    if (next_cap > limit) {
        next_cap = limit;
    }

    grown = (char *)realloc(*buf, next_cap);
    if (lib_unlikely(grown == NULL)) {
        return -1;
    }
    *buf = grown;
    *cap = next_cap;

    return 0;
}

/**
 * Append a raw string with an optional separator (such as " " or " && ") to `buf`.
 *
 * @param[in,out] buf  Heap command buffer.
 * @param[in,out] len  Current byte length excluding NUL.
 * @param[in,out] cap  Current allocated capacity in bytes.
 * @param[in]     sep  Optional separator inserted before `str` when `buf` is non-empty.
 * @param[in]     str  Raw string to append (NULL or empty is a safe no-op).
 * @return             0 on success, -1 on length cap exceed, overflow, or OOM.
 */
static int exec_append_raw(char **buf, size_t *len, size_t *cap,
                           const char *sep, const char *str)
{
    size_t slen   = 0u;
    size_t plen   = 0u;
    size_t needed = 0u;

    if (str == NULL || str[0] == '\0') {
        return 0;
    }
    if (buf == NULL || *buf == NULL || len == NULL || cap == NULL) {
        return -1;
    }

    slen = strlen(str);
    plen = (*len > 0u && sep != NULL) ? strlen(sep) : 0u;

    /* Guard against unbounded command strings and size_t arithmetic overflow */
    if (slen > EXEC_MAX_CMD_LEN ||
        plen > SIZE_MAX - *len - 1u ||
        slen > SIZE_MAX - (*len + plen + 1u)) {
        return -1;
    }

    needed = *len + plen + slen + 1u;
    if (exec_buf_reserve(buf, cap, needed, 0u) != 0) {
        return -1;
    }

    if (plen > 0u) {
        memcpy(*buf + *len, sep, plen);
        *len += plen;
    }
    memcpy(*buf + *len, str, slen + 1u);
    *len += slen;
    return 0;
}

/**
 * Append a single-quoted shell argument to `buf`, separating tokens with a space.
 *
 * @param[in,out] buf  Heap command buffer.
 * @param[in,out] len  Current byte length excluding NUL.
 * @param[in,out] cap  Current allocated capacity in bytes.
 * @param[in]     arg  Non-empty argument string to quote and append.
 * @return             0 on success, -1 on invalid input, overflow, or OOM.
 */
static int exec_append_quoted_arg(char **buf, size_t *len, size_t *cap, const char *arg)
{
    char  *quoted = NULL;
    size_t qlen   = 0u;
    size_t sep_sz = 0u;
    size_t needed = 0u;

    if (buf == NULL || *buf == NULL || len == NULL || cap == NULL ||
        arg == NULL || arg[0] == '\0') {
        return -1;
    }

    quoted = exec_shell_quote_single(arg);
    if (quoted == NULL) {
        return -1;
    }

    qlen   = strlen(quoted);
    sep_sz = (*len > 0u) ? 1u : 0u;

    /* Layout: [optional ' '] + '\'' + quoted + '\'' + '\0' */
    if (qlen > SIZE_MAX - *len - sep_sz - 3u) {
        free(quoted);
        return -1;
    }
    needed = *len + sep_sz + qlen + 3u;
    if (exec_buf_reserve(buf, cap, needed, 0u) != 0) {
        free(quoted);
        return -1;
    }

    if (sep_sz > 0u) {
        (*buf)[(*len)++] = ' ';
    }
    (*buf)[(*len)++] = '\'';
    memcpy(*buf + *len, quoted, qlen);
    *len += qlen;
    (*buf)[(*len)++] = '\'';
    (*buf)[*len]     = '\0';

    free(quoted);
    return 0;
}

/**
 * Build the inner shell command string from structured `argv` (with optional `target`
 * and trailing `cmd`) or fall back to `cmd` (with optional `target`).
 *
 * @param[in] req  Execution request containing `argv`, `cmd`, and/or `target`.
 * @return         Heap-allocated command string, or NULL on invalid input or OOM.
 */
static char *exec_resolve_inner_cmd(const lib_exec_req_t *req)
{
    size_t      cap        = 256u;
    size_t      len        = 0u;
    char       *buf        = NULL;
    size_t      i          = 0u;
    const char *target     = NULL;
    int         has_target = 0;

    if (req == NULL) {
        return NULL;
    }

    target = (req->target != NULL && req->target[0] != '\0') ? req->target : NULL;

    /* Primary path: build a quoted command from structured argv */
    if (req->argv != NULL && req->argv[0] != NULL && req->argv[0][0] != '\0') {
        buf = (char *)malloc(cap);
        if (lib_unlikely(buf == NULL)) {
            return NULL;
        }
        buf[0] = '\0';

        for (i = 0u; req->argv[i] != NULL; i++) {
            if (i >= EXEC_MAX_ARGV_LEN || req->argv[i][0] == '\0') {
                free(buf);
                return NULL;
            }
            if (target != NULL && strcmp(req->argv[i], target) == 0) {
                has_target = 1;
            }
            if (exec_append_quoted_arg(&buf, &len, &cap, req->argv[i]) != 0) {
                free(buf);
                return NULL;
            }
        }

        /* Append explicit target when caller did not already include it in argv */
        if (target != NULL && !has_target &&
            exec_append_quoted_arg(&buf, &len, &cap, target) != 0) {
            free(buf);
            return NULL;
        }

        /* Chain optional raw cmd after argv execution */
        if (exec_append_raw(&buf, &len, &cap, " && ", req->cmd) != 0) {
            free(buf);
            return NULL;
        }
        return buf;
    }

    /* Fallback path: use raw cmd directly, appending target if supplied */
    if (req->cmd != NULL && req->cmd[0] != '\0') {
        size_t clen = strlen(req->cmd);
        if (clen > EXEC_MAX_CMD_LEN) {
            return NULL;
        }

        cap = clen + 1u;
        buf = (char *)malloc(cap);
        if (lib_unlikely(buf == NULL)) {
            return NULL;
        }
        memcpy(buf, req->cmd, clen + 1u);
        len = clen;

        if (exec_append_raw(&buf, &len, &cap, " ", target) != 0) {
            free(buf);
            return NULL;
        }
        return buf;
    }

    return NULL;
}

/**
 * Return non-zero if `c` can belong to a target token (IP, CIDR, host, or URL).
 */
static int exec_is_token_char(unsigned char c)
{
    return isalnum(c) ||
           c == '_' || c == '.' || c == '-' ||
           c == '/' || c == ':' || c == '@';
}

/**
 * Check whether the span `[start, start + len)` inside `str` has valid token
 * boundaries on both sides so substrings inside larger tokens do not match.
 */
static int exec_has_token_boundary(const char *str, const char *start, size_t len)
{
    int  left_ok  = (start == str) || !exec_is_token_char((unsigned char)start[-1]);
    char after    = start[len];
    int  right_ok = (after == '\0') || !exec_is_token_char((unsigned char)after);

    return left_ok && right_ok;
}

/**
 * Match a single non-empty scope token against `candidate` under `mode`.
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

    /* Prefix mode only checks the beginning of candidate */
    if (mode == LIB_EXEC_SCOPE_PREFIX) {
        if (strncmp(candidate, scope_item, item_len) != 0) {
            return 0;
        }
        return exec_has_token_boundary(candidate, candidate, item_len);
    }

    if (mode != LIB_EXEC_SCOPE_CONTAINS) {
        return 0;
    }

    /* Contains mode scans for any boundary-aligned occurrence in candidate */
    p = candidate;
    while ((p = strstr(p, scope_item)) != NULL) {
        if (exec_has_token_boundary(candidate, p, item_len)) {
            return 1;
        }
        p += item_len;
    }

    return 0;
}

/**
 * Return non-zero if `candidate` matches at least one delimited token in
 * `allowed_scope` under `mode`.
 */
static int exec_candidate_in_scope(const char            *candidate,
                                   const char            *allowed_scope,
                                   lib_exec_scope_mode_t  mode)
{
    char  *copy    = NULL;
    char  *saveptr = NULL;
    char  *tok     = NULL;
    int    oom     = 0;
    int    matched = 0;

    if (candidate == NULL || candidate[0] == '\0' ||
        allowed_scope == NULL || allowed_scope[0] == '\0') {
        return 0;
    }

    copy = lib_strdup_ex(allowed_scope, &oom);
    if (lib_unlikely(oom || copy == NULL)) {
        free(copy);
        return 0;
    }

    /* Split multi-target scope strings by common delimiters */
    tok = strtok_r(copy, ",; \t\r\n", &saveptr);
    while (tok != NULL) {
        if (exec_match_single_scope_item(candidate, tok, mode)) {
            matched = 1;
            break;
        }
        tok = strtok_r(NULL, ",; \t\r\n", &saveptr);
    }

    free(copy);
    return matched;
}

/**
 * Validate `req` (or `resolved_cmd` when no explicit `target` is given) against
 * `ctx->allowed_scope` using `eff_mode`.
 */
static int exec_scope_check(const lib_exec_ctx_t *ctx,
                            const lib_exec_req_t *req,
                            const char           *resolved_cmd,
                            lib_exec_scope_mode_t eff_mode)
{
    const char *target = NULL;

    switch (eff_mode) {
    case LIB_EXEC_SCOPE_NONE:
        return 1;
    case LIB_EXEC_SCOPE_CONTAINS:
    case LIB_EXEC_SCOPE_PREFIX:
        break;
    default:
        /* Reject unrecognized or out-of-range enum values */
        return 0;
    }

    /* Fail closed when scope enforcement is active but no allowed_scope is configured */
    if (ctx == NULL || ctx->allowed_scope == NULL || ctx->allowed_scope[0] == '\0') {
        return 0;
    }

    target = (req != NULL && req->target != NULL && req->target[0] != '\0')
                 ? req->target
                 : NULL;

    if (target != NULL) {
        if (!exec_candidate_in_scope(target, ctx->allowed_scope, eff_mode)) {
            return 0;
        }
        /* Guard against extra out-of-scope targets embedded in an accompanying cmd */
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
        /**
         * Read chunks from the pipe until EOF or error. We ignore the actual data read
         * since we are just draining the pipe to prevent the child process from blocking.
         * If fread returns 0, we check for errors. If the error is EINTR, 
         * we clear the error and continue reading. Otherwise, we break the loop.
         */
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


/**
 * Build the host-side shell command string that executes `inner_cmd` inside
 * `container_id` under a host `timeout` deadline.
 *
 * @param[in] container_id  Target Docker container name or ID.
 * @param[in] inner_cmd     Command string to run inside `/bin/sh -c`.
 * @param[in] timeout_s     Positive timeout in seconds for outer `timeout` command.
 * @return                  Heap-allocated host command string, or NULL on error/OOM.
 */
static char *exec_build_docker_cmd(const char *container_id,
                                   const char *inner_cmd,
                                   int         timeout_s)
{
    char  *quoted_cmd = NULL;
    char  *quoted_ctr = NULL;
    char  *docker_cmd = NULL;
    size_t cmd_q_len  = 0u;
    size_t ctr_q_len  = 0u;
    size_t need_sz    = 0u;

    if (container_id == NULL || container_id[0] == '\0' ||
        inner_cmd == NULL || inner_cmd[0] == '\0' || timeout_s <= 0) {
        return NULL;
    }

    quoted_cmd = exec_shell_quote_single(inner_cmd);
    quoted_ctr = exec_shell_quote_single(container_id);
    if (lib_unlikely(quoted_cmd == NULL || quoted_ctr == NULL)) {
        free(quoted_cmd);
        free(quoted_ctr);
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to shell-quote sandbox command");
        return NULL;
    }

    cmd_q_len = strlen(quoted_cmd);
    ctr_q_len = strlen(quoted_ctr);
    /* Reserve space for "timeout -k 5 %d docker exec '' /bin/sh -c '' 2>&1" + NUL */
    if (lib_unlikely(cmd_q_len > SIZE_MAX - ctr_q_len - 128u)) {
        free(quoted_cmd);
        free(quoted_ctr);
        return NULL;
    }

    need_sz = cmd_q_len + ctr_q_len + 128u;
    docker_cmd = (char *)malloc(need_sz);
    if (lib_unlikely(docker_cmd == NULL)) {
        free(quoted_cmd);
        free(quoted_ctr);
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to allocate docker exec command buffer");
        return NULL;
    }

    (void)snprintf(docker_cmd, need_sz,
                   "timeout -k 5 %d docker exec '%s' /bin/sh -c '%s' 2>&1",
                   timeout_s,
                   quoted_ctr,
                   quoted_cmd);
    free(quoted_cmd);
    free(quoted_ctr);
    return docker_cmd;
}

/**
 * Read up to `max_bytes` from `fp` into a dynamically grown NUL-terminated buffer.
 * Drains remaining stream data when `max_bytes` is reached and sets `*out_truncated`.
 *
 * @param[in]  fp             Open pipe stream to read from.
 * @param[in]  max_bytes      Maximum captured output bytes (excluding NUL).
 * @param[out] out_len        Captured byte count excluding NUL.
 * @param[out] out_truncated  Set to 1 if output hit `max_bytes` or buffer growth failed.
 * @return                    Heap-allocated NUL-terminated output buffer, or NULL on OOM.
 */
static char *exec_read_bounded_output(FILE   *fp,
                                      size_t  max_bytes,
                                      size_t *out_len,
                                      int    *out_truncated)
{
    size_t max_buf_cap = 0u;
    size_t init_cap    = 0u;
    size_t cap         = 0u;
    size_t used        = 0u;
    char  *buf         = NULL;
    int    truncated   = 0;

    if (fp == NULL || out_len == NULL || out_truncated == NULL) {
        return NULL;
    }

    *out_len       = 0u;
    *out_truncated = 0;

    max_buf_cap = (max_bytes < SIZE_MAX) ? (max_bytes + 1u) : SIZE_MAX;
    init_cap    = (max_buf_cap < EXEC_READ_CHUNK_B * 2u)
                     ? max_buf_cap
                     : (EXEC_READ_CHUNK_B * 2u);
    if (init_cap == 0u) {
        init_cap = 1u;
    }

    buf = (char *)malloc(init_cap);
    if (lib_unlikely(buf == NULL)) {
        return NULL;
    }
    buf[0] = '\0';
    cap    = init_cap;

    while (!feof(fp)) {
        char   chunk[EXEC_READ_CHUNK_B];
        size_t n = fread(chunk, 1u, sizeof(chunk), fp);

        /**
         * Handle read errors and EOF. If we hit EOF, we break the loop. 
         * If we hit an error that is EINTR, we clear the error and continue reading. 
         * Any other error will also break the loop.
         */
        if (n == 0u) {
            if (ferror(fp) && errno == EINTR) {
                clearerr(fp);
                continue;
            }
            break;
        }

        if (used >= max_bytes) {
            truncated = 1;
            exec_drain_pipe(fp);
            break;
        }

        if (used + n > max_bytes) {
            n = max_bytes - used;
            truncated = 1;
        }

        if (n > SIZE_MAX - used - 1u ||
            exec_buf_reserve(&buf, &cap, used + n + 1u, max_buf_cap) != 0) {
            /* Keep whatever valid bytes were already captured before hitting limit/OOM */
            truncated = 1;
            exec_drain_pipe(fp);
            break;
        }

        memcpy(buf + used, chunk, n);
        used += n;
        buf[used] = '\0';

        if (truncated) {
            exec_drain_pipe(fp);
            break;
        }
    }

    *out_len       = used;
    *out_truncated = truncated;
    return buf;
}

/**
 * Execute a structured or shell command inside the sandbox via popen with timeout
 * and output size bounds.
 */
lib_exec_err_t lib_exec_run(lib_exec_ctx_t       *ctx,
                            const lib_exec_req_t *req,
                            lib_exec_res_t       *out_res)
{
    lib_exec_scope_mode_t eff_mode   = LIB_EXEC_SCOPE_NONE;
    char                 *inner_cmd  = NULL;
    char                 *docker_cmd = NULL;
    char                 *buf        = NULL;
    size_t                used       = 0u;
    size_t                max_bytes  = 0u;
    int                   timeout_s  = 0;
    int                   truncated  = 0;
    int                   raw_status = -1;
    FILE                 *fp         = NULL;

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

    docker_cmd = exec_build_docker_cmd(ctx->container_id, inner_cmd, timeout_s);
    free(inner_cmd);
    inner_cmd = NULL;
    if (lib_unlikely(docker_cmd == NULL)) {
        return LIB_EXEC_ERR_MEM;
    }

    fp = popen(docker_cmd, "r");
    free(docker_cmd);
    docker_cmd = NULL;
    if (lib_unlikely(fp == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_IO,
                         "popen failed while invoking docker exec");
        return LIB_EXEC_ERR_SPAWN;
    }

    buf = exec_read_bounded_output(fp, max_bytes, &used, &truncated);
    raw_status = exec_pclose_eintr(fp);
    fp = NULL;

    if (lib_unlikely(buf == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to allocate output buffer");
        return LIB_EXEC_ERR_MEM;
    }

    out_res->output     = buf;
    out_res->output_len = used;
    out_res->truncated  = truncated;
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

/**
 * Parse an optional `"argv"` JSON array from `root` into a heap-allocated
 * NULL-terminated string array.
 *
 * @param[in]  root     Parsed cJSON root object.
 * @param[out] out_err  0 when `"argv"` is absent/null, -1 on invalid JSON type/value,
 *                      -2 on memory allocation failure.
 * @return              Heap-allocated NULL-terminated `char **` on success, or NULL.
 */
static char **exec_parse_argv_json(const cJSON *root, int *out_err)
{
    const cJSON *jargv    = NULL;
    size_t       n        = 0u;
    size_t       cnt      = 0u;
    size_t       i        = 0u;
    int          err_code = 0;
    char       **arr      = NULL;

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

    /* Reject non-array values (such as string, object, number, or bool) */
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

        /* Every element in argv must be a non-empty string */
        if (!cJSON_IsString(item) || item->valuestring == NULL || item->valuestring[0] == '\0') {
            err_code = -1;
            break;
        }

        arr[cnt] = lib_strdup_ex(item->valuestring, &oom);
        if (lib_unlikely(oom || arr[cnt] == NULL)) {
            free(arr[cnt]);
            arr[cnt] = NULL;
            err_code = -2;
            break;
        }
        cnt++;
    }

    if (err_code != 0) {
        exec_free_argv(arr);
        if (out_err != NULL) {
            *out_err = err_code;
        }
        return NULL;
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
    /**
     * If the cJSON object is not NULL, attempt 
     * to print it as an unformatted JSON string.
     * After printing, delete the cJSON object to free its memory.
     */
    if (obj != NULL) {
        raw = cJSON_PrintUnformatted(obj);
        cJSON_Delete(obj);
    }
    /**
     * If cJSON_PrintUnformatted succeeded, duplicate 
     * the raw string to ensure it is heap-allocated.
     * Free the raw string after duplication to avoid memory leaks.
     */
    if (raw != NULL) {
        dup = lib_strdup_ex(raw, out_oom);
        free(raw);
        return dup;
    }

    /**
     * If the object is NULL or cJSON_PrintUnformatted failed, 
     * return a fallback JSON string.
     */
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

int lib_exec_argv(char *const argv[])
{
    if (argv == NULL || argv[0] == NULL || argv[0][0] == '\0') {
        log_error("lib_exec_argv: invalid argv");
        return -1;
    }

    /**
     * Flush all open output streams to ensure that any buffered data is written
     * before forking a new process. This prevents duplicate output in the child
     * process and ensures that the parent process's output is up-to-date.
     */
    fflush(NULL);

    pid_t pid = fork();
    if (pid < 0) {
        log_error("lib_exec_argv: fork failed: %s", strerror(errno));
        return -1;
    }

    if (pid == 0) {
        execvp(argv[0], argv);
        log_error("lib_exec_argv: execvp(%s) failed: %s", argv[0], strerror(errno));
        _exit(127);
    }

    
    /**
     * Wait for the child process to terminate. If waitpid returns an error, check if it was
     * due to an interrupt (EINTR). If so, continue waiting. 
     * If the error is not EINTR, log the error and return -1 to indicate failure.
     */
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            log_error("lib_exec_argv: waitpid failed: %s", strerror(errno));
            /* Best-effort reap if child is already stopped/exited; 
             * do not block if still running. */
            (void)waitpid(pid, NULL, WNOHANG);
            return -1;
        }
    }

    /**
     * Check the termination status of the child process. 
     * If it exited normally, retrieve the exit code.
     * If the exit code is 0, return success. Otherwise, 
     * log an error and return failure. If the child was 
     * terminated by a signal, log the signal number and return failure.
     */
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 0) {
            return 0;
        }
        log_error("lib_exec_argv: '%s' exited with status %d", argv[0], code);
        return -1;
    }

    /**
     * If the child process was terminated by a signal, 
     * log the signal number and return failure.
     */
    if (WIFSIGNALED(status)) {
        log_error("lib_exec_argv: '%s' terminated by signal %d", argv[0], WTERMSIG(status));
        return -1;
    }

    log_error("lib_exec_argv: unexpected child termination state");
    return -1;
}