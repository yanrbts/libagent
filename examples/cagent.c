/**
 * Copyright (c) 2026 yanrbts
 *
 * Industrial-grade penetration-testing agent wired with lib_cfg, lib_error,
 * lib_http, lib_llm, lib_tool, lib_skill, lib_exec, lib_agent, lib_loop, and lib_mcp.
 */

#include "lib_agent.h"
#include "lib_cfg.h"
#include "lib_error.h"
#include "lib_exec.h"
#include "lib_http.h"
#include "lib_llm.h"
#include "lib_loop.h"
#include "lib_mcp.h"
#include "lib_skill.h"
#include "lib_tool.h"
#include "util.h"

#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PENTEST_MAX_MSGS 48u

static const char pt_sys_prompt[] =
    "You are an autonomous penetration testing operator operating strictly within "
    "the authorized engagement scope.\n\n"
    "Operational Rules:\n"
    "1. Scope Enforcement: Never scan, probe, or interact with hosts, domains, or "
    "CIDRs outside the explicitly authorized scope. Abort and report if a target "
    "resolves outside scope.\n"
    "2. Methodology: Follow a structured workflow—passive/active reconnaissance, "
    "service enumeration, vulnerability verification, and evidence collection. "
    "Validate findings with minimal-impact proof rather than destructive actions.\n"
    "3. Tool Execution: Use `sandbox_exec` or registered Kali MCP tools. Pass "
    "explicit timeouts, bounded port/rate flags, and non-interactive arguments "
    "(e.g., `-Pn`, `--batch`, `-T3`) to prevent hanging or noisy floods. Avoid "
    "redundant scans when prior output already answers the question.\n"
    "4. Reporting: Conclude with a concise, technical report covering Executive "
    "Summary, Target & Scope, Confirmed Findings (with severity, affected asset, "
    "and reproduction evidence), and Actionable Remediation.";

typedef struct pentest_mcp_call_ctx {
    lib_mcp_ctx_t *mcp;
    char          *tool_name;
} pt_mcp_call_ctx_t;

/**
 * Runtime application context holding subsystem handles, configuration references,
 * conversation state, and execution results for a penetration-testing agent run.
 */
typedef struct pentest_app_ctx {
    lib_loop_t             *loop;          /* Event/execution loop scheduling agent steps and messages */
    lib_skill_reg_t        *skills;        /* Borrowed skill registry associated with the loop (do not free directly) */
    lib_http_ctx_t         *http;          /* HTTP client context used for outbound LLM requests */
    lib_llm_ctx_t          *llm;           /* LLM client context managing chat completion calls */
    lib_exec_ctx_t         *exec;          /* Sandbox command execution context with scope and resource limits */
    lib_tool_reg_t         *tools;         /* Tool registry holding callable tools (built-in + MCP) */
    lib_mcp_ctx_t          *mcp;           /* MCP stdio client session connected to Kali sandbox */
    lib_mcp_tool_t         *mcp_tools;     /* Remote MCP tool metadata array fetched via lib_mcp_tools */
    size_t                  mcp_tool_cnt;  /* Number of elements in mcp_tools */
    pt_mcp_call_ctx_t      *mcp_call_ctxs; /* Per-tool callback contexts passed as tool_ctx */

    const char             *agent_name;    /* Logical name of this agent in the loop; non-NULL during run */
    const char             *role_tag;      /* Role/skill tag injected into prompt/context; optional */
    const char             *next_agent;    /* Downstream agent name for handoff messages; optional */
    const char             *allowed_scope; /* Authorized target/scope string for prompts and scope checks */

    int                     task_loaded;   /* Non-zero once initial task and system/user prompts are seeded */
    int                     finalized;     /* Non-zero once a final assistant response has been produced */
    char                    target[256];   /* Normalized target string popped from the agent inbox */
    lib_llm_msg_t           history[PENTEST_MAX_MSGS]; /* Ordered chat history (system, user, assistant, tool) */
    size_t                  hist_cnt;      /* Number of active entries currently stored in history */
    lib_llm_tool_call_t    *pending_calls; /* Heap array of tool calls awaiting execution in the current turn */
    size_t                  pending_cnt;   /* Number of elements in pending_calls */
    char                    final_report[8192]; /* Buffer storing the final summary/report text */
} pt_ctx_t;

/**
 * Print CLI usage instructions to standard output.
 *
 * @param[in] prog_name  Executable name from argv[0].
 */
static void pentest_print_usage(const char *prog_name)
{
    const char *name = (prog_name != NULL && prog_name[0] != '\0')
                           ? prog_name
                           : "cagent";
    (void)printf("Usage: %s [-c <config.json>] [target]\n"
                 "  -c, --config <path>  Path to JSON configuration file\n"
                 "  -t, --target <target>  Target for the penetration test\n"
                 "  -i, --install        Install required dependencies\n"
                 "  -h, --help           Show this help message\n",
                 name);
}

/**
 * Trim leading and trailing whitespace/newline characters in place.
 *
 * @param[in,out] buf  Mutable NUL-terminated string buffer (NULL-safe).
 */
static void pentest_trim_str(char *buf)
{
    size_t len   = 0u;
    size_t start = 0u;

    if (buf == NULL || buf[0] == '\0') {
        return;
    }
    len = strlen(buf);
    while (len > 0u && (buf[len - 1u] == '\n' || buf[len - 1u] == '\r' ||
                        buf[len - 1u] == ' '  || buf[len - 1u] == '\t')) {
        buf[--len] = '\0';
    }
    while (buf[start] == ' ' || buf[start] == '\t' ||
           buf[start] == '\r' || buf[start] == '\n') {
        start++;
    }
    if (start > 0u) {
        memmove(buf, buf + start, len - start + 1u);
    }
}

/**
 * Route structured library diagnostics to stdout (warnings) or stderr.
 *
 * @param[in] err       Diagnostic record emitted by a library component.
 * @param[in] userdata  Unused context pointer.
 */
static void pentest_err_sink(const lib_err_t *err, void *userdata)
{
    FILE *out = stderr;

    (void)userdata;
    if (err == NULL) {
        return;
    }
    if (err->severity == LIB_ERR_SEV_WARN) {
        out = stdout;
    }
    (void)fprintf(out, "[%s][%s:%s] retry=%d errno=%d status=%d %s\n",
                  lib_err_severity_str(err->severity),
                  lib_err_domain_str(err->domain),
                  lib_err_code_str(err->code),
                  err->retryable,
                  err->sys_errno,
                  err->status_code,
                  err->msg);
}

/**
 * Free an array of LLM tool calls and all owned strings.
 *
 * @param[in,out] calls  Tool call array to release (NULL-safe).
 * @param[in]     cnt    Number of elements in calls.
 */
static void pentest_free_calls(lib_llm_tool_call_t *calls, size_t cnt)
{
    size_t i = 0u;

    if (calls == NULL || cnt == 0u) {
        return;
    }
    for (i = 0u; i < cnt; i++) {
        free(calls[i].id);
        free(calls[i].name);
        free(calls[i].args_json);
    }
    free(calls);
}

/**
 * Deep-copy an array of LLM tool calls onto the heap.
 *
 * @param[in] src  Source tool call array.
 * @param[in] cnt  Number of elements in src.
 * @return         Newly allocated copy on success, or NULL on invalid input/OOM.
 */
static lib_llm_tool_call_t *pentest_dup_calls(const lib_llm_tool_call_t *src, size_t cnt)
{
    lib_llm_tool_call_t *dst = NULL;
    size_t               i   = 0u;
    int                  oom = 0;

    if (src == NULL || cnt == 0u) {
        return NULL;
    }
    dst = (lib_llm_tool_call_t *)calloc(cnt, sizeof(*dst));
    if (lib_unlikely(dst == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_NOMEM,
                         "failed to allocate tool call array");
        return NULL;
    }
    for (i = 0u; i < cnt; i++) {
        if (src[i].id != NULL) {
            dst[i].id = lib_strdup_ex(src[i].id, &oom);
            if (lib_unlikely(oom || dst[i].id == NULL)) {
                pentest_free_calls(dst, cnt);
                return NULL;
            }
        }
        if (src[i].name != NULL) {
            dst[i].name = lib_strdup_ex(src[i].name, &oom);
            if (lib_unlikely(oom || dst[i].name == NULL)) {
                pentest_free_calls(dst, cnt);
                return NULL;
            }
        }
        if (src[i].args_json != NULL) {
            dst[i].args_json = lib_strdup_ex(src[i].args_json, &oom);
            if (lib_unlikely(oom || dst[i].args_json == NULL)) {
                pentest_free_calls(dst, cnt);
                return NULL;
            }
        }
    }
    return dst;
}

/**
 * Free owned heap members inside a message item array without freeing the array itself.
 *
 * @param[in,out] items  Message items to release (NULL-safe).
 * @param[in]     cnt    Number of items in items.
 */
static void pentest_free_msgs(lib_llm_msg_t *items, size_t cnt)
{
    size_t i = 0u;

    if (items == NULL) {
        return;
    }
    for (i = 0u; i < cnt; i++) {
        free((void *)items[i].content);
        free((void *)items[i].tool_call_id);
        free((void *)items[i].name);
        pentest_free_calls(items[i].tool_calls, items[i].tool_count);
    }
}

/**
 * Evict oldest complete turn(s) after the initial system/user pair while keeping
 * assistant tool_calls aligned with their corresponding tool response messages.
 *
 * @param[in,out] ctx  Application context holding message history.
 * @return             0 on success, or -1 if no evictable turn boundary exists.
 */
static int pentest_compact_history(pt_ctx_t *ctx)
{
    size_t keep_head = (ctx->hist_cnt >= 2u) ? 2u : ctx->hist_cnt;
    size_t drop_cnt  = 0u;
    size_t tail_cnt  = 0u;

    if (ctx->hist_cnt < PENTEST_MAX_MSGS) {
        return 0;
    }
    if (ctx->hist_cnt <= keep_head + 1u) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_STATE,
                         "message history full without evictable turns");
        return -1;
    }

    drop_cnt = 1u;
    while (keep_head + drop_cnt < ctx->hist_cnt &&
           ctx->history[keep_head + drop_cnt].role == LIB_LLM_ROLE_TOOL) {
        drop_cnt++;
    }
    if (keep_head + drop_cnt >= ctx->hist_cnt) {
        drop_cnt = ctx->hist_cnt - keep_head - 1u;
    }

    pentest_free_msgs(&ctx->history[keep_head], drop_cnt);

    tail_cnt = ctx->hist_cnt - (keep_head + drop_cnt);
    if (tail_cnt > 0u) {
        memmove(&ctx->history[keep_head],
                &ctx->history[keep_head + drop_cnt],
                tail_cnt * sizeof(ctx->history[0]));
    }
    ctx->hist_cnt = keep_head + tail_cnt;
    memset(&ctx->history[ctx->hist_cnt], 0,
           (PENTEST_MAX_MSGS - ctx->hist_cnt) * sizeof(ctx->history[0]));
    return 0;
}

/**
 * Append a message entry to conversation history, compacting when at capacity.
 *
 * @param[in,out] ctx           Target context owning history storage.
 * @param[in]     role          Chat message role.
 * @param[in]     content       Optional text body.
 * @param[in]     tool_call_id  Optional tool call identifier for tool responses.
 * @param[in]     name          Optional tool or speaker name.
 * @param[in]     calls         Optional tool call descriptors for assistant turns.
 * @param[in]     call_cnt      Number of elements in calls.
 * @return                      0 on success, or -1 on error.
 */
static int pentest_add_msg(pt_ctx_t           *ctx,
                           lib_llm_role_t               role,
                           const char                  *content,
                           const char                  *tool_call_id,
                           const char                  *name,
                           const lib_llm_tool_call_t   *calls,
                           size_t                       call_cnt)
{
    lib_llm_msg_t *item = NULL;
    int            oom  = 0;

    if (lib_unlikely(ctx == NULL)) {
        return -1;
    }
    if (ctx->hist_cnt >= PENTEST_MAX_MSGS && pentest_compact_history(ctx) != 0) {
        return -1;
    }

    item = &ctx->history[ctx->hist_cnt];
    memset(item, 0, sizeof(*item));
    item->role = role;

    if (content != NULL) {
        item->content = lib_strdup_ex(content, &oom);
        if (lib_unlikely(oom || item->content == NULL)) {
            pentest_free_msgs(item, 1u);
            return -1;
        }
    }
    if (tool_call_id != NULL) {
        item->tool_call_id = lib_strdup_ex(tool_call_id, &oom);
        if (lib_unlikely(oom || item->tool_call_id == NULL)) {
            pentest_free_msgs(item, 1u);
            return -1;
        }
    }
    if (name != NULL) {
        item->name = lib_strdup_ex(name, &oom);
        if (lib_unlikely(oom || item->name == NULL)) {
            pentest_free_msgs(item, 1u);
            return -1;
        }
    }
    if (calls != NULL && call_cnt > 0u) {
        item->tool_calls = pentest_dup_calls(calls, call_cnt);
        if (lib_unlikely(item->tool_calls == NULL)) {
            pentest_free_msgs(item, 1u);
            return -1;
        }
        item->tool_count = call_cnt;
    }

    ctx->hist_cnt++;
    return 0;
}

/**
 * Reset per-run history, pending tool calls, and task/report state.
 *
 * @param[in,out] ctx  Context whose run-scoped state should be cleared (NULL-safe).
 */
static void pentest_reset_run_state(pt_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    pentest_free_calls(ctx->pending_calls, ctx->pending_cnt);
    ctx->pending_calls = NULL;
    ctx->pending_cnt   = 0u;
    pentest_free_msgs(ctx->history, ctx->hist_cnt);
    memset(ctx->history, 0, sizeof(ctx->history));
    ctx->hist_cnt        = 0u;
    ctx->task_loaded     = 0;
    ctx->finalized       = 0;
    ctx->target[0]       = '\0';
    ctx->final_report[0] = '\0';
}

/**
 * LLM transport callback sending JSON POST requests via lib_http_ctx_t.
 */
static lib_llm_err_t pentest_llm_post_cb(void          *io_ctx,
                                         const char    *url,
                                         const char    *api_key,
                                         const char    *body_json,
                                         size_t         body_len,
                                         int            timeout_ms,
                                         size_t         max_resp_sz,
                                         char         **out_body,
                                         size_t        *out_len,
                                         int           *out_status)
{
    lib_http_ctx_t *http = (lib_http_ctx_t *)io_ctx;
    lib_http_res_t  hres;
    lib_http_err_t  hrc  = LIB_HTTP_OK;
    char           *copy = NULL;

    (void)body_len;
    (void)max_resp_sz;

    memset(&hres, 0, sizeof(hres));
    if (lib_unlikely(http == NULL || body_json == NULL ||
                     out_body == NULL || out_len == NULL || out_status == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INVALID_ARG,
                         "invalid arguments in pentest_llm_post_cb");
        return LIB_LLM_ERR_ARG;
    }

    *out_body   = NULL;
    *out_len    = 0u;
    *out_status = 0;

    hrc = lib_http_post_json(http, url, api_key, body_json, timeout_ms, &hres);
    if (lib_unlikely(hrc != LIB_HTTP_OK)) {
        lib_http_free_res(&hres);
        if (hrc == LIB_HTTP_ERR_TIMEOUT) {
            return LIB_LLM_ERR_TIMEOUT;
        }
        if (hrc == LIB_HTTP_ERR_NOMEM) {
            return LIB_LLM_ERR_MEM;
        }
        return LIB_LLM_ERR_IO;
    }

    *out_status = hres.status_code;
    if (hres.body != NULL && hres.body_len > 0u) {
        copy = (char *)malloc(hres.body_len + 1u);
        if (lib_unlikely(copy == NULL)) {
            lib_http_free_res(&hres);
            lib_err_emit(LIB_ERR_DOM_LLM, LIB_ERR_NOMEM, errno, *out_status,
                         "failed to copy LLM HTTP response");
            return LIB_LLM_ERR_MEM;
        }
        memcpy(copy, hres.body, hres.body_len);
        copy[hres.body_len] = '\0';
        *out_body = copy;
        *out_len  = hres.body_len;
    }

    lib_http_free_res(&hres);
    return LIB_LLM_OK;
}

/**
 * Build a heap-allocated system prompt combining the static base prompt,
 * optional role/scope metadata, and active skill instructions.
 * Caller must free() the returned string.
 */
static char *pt_build_sys_prompt(const pt_ctx_t *ctx)
{
    const char *role         = NULL;
    const char *scope        = NULL;
    char       *skill_prompt = NULL;
    const char *skill_part   = "";
    const char *role_hdr     = "";
    const char *role_val     = "";
    const char *scope_hdr    = "";
    const char *scope_val    = "";
    const char *skill_sep    = "";
    char       *out          = NULL;
    int         needed       = 0;

    if (ctx == NULL) {
        return NULL;
    }

    if (ctx->role_tag != NULL && ctx->role_tag[0] != '\0') {
        role     = ctx->role_tag;
        role_hdr = "\nRole: ";
        role_val = role;
    }

    if (ctx->allowed_scope != NULL && ctx->allowed_scope[0] != '\0') {
        scope     = ctx->allowed_scope;
        scope_hdr = "\nAuthorized scope: ";
        scope_val = scope;
    }

    if (ctx->skills != NULL) {
        if (lib_skill_build_prompt(ctx->skills, "\n\n", &skill_prompt) != LIB_SKILL_OK ||
            skill_prompt == NULL || skill_prompt[0] == '\0') {
            free(skill_prompt);
            skill_prompt = NULL;
        } else {
            skill_part = skill_prompt;
            skill_sep  = "\n\n";
        }
    }

    /**
     * Compute the required buffer size for the combined system prompt, including
     * the static base prompt, optional role/scope lines, and skill instructions.
     * Use snprintf(NULL, 0) to calculate the length without writing to a buffer.
     * Allocate the buffer and format the final prompt string.
     * Free the temporary skill_prompt after copying its content.
     * Return the heap-allocated prompt string, or NULL on allocation failure.
     */
    needed = snprintf(NULL, 0u, "%s%s%s%s%s%s%s",
                      pt_sys_prompt,
                      role_hdr, role_val,
                      scope_hdr, scope_val,
                      skill_sep, skill_part);
    if (needed < 0) {
        free(skill_prompt);
        return NULL;
    }

    out = (char *)malloc((size_t)needed + 1u);
    if (lib_unlikely(out == NULL)) {
        free(skill_prompt);
        return NULL;
    }

    (void)snprintf(out, (size_t)needed + 1u, "%s%s%s%s%s%s%s",
                   pt_sys_prompt,
                   role_hdr, role_val,
                   scope_hdr, scope_val,
                   skill_sep, skill_part);

    free(skill_prompt);
    return out;
}

/**
 * Pop a task target from the agent inbox once and seed initial system and user messages.
 *
 * @return 0 on success or when no valid task is available, -1 on allocation failure.
 */
static int pt_seed_task_if_needed(pt_ctx_t *ctx)
{
    lib_loop_msg_t msg;
    char          *sys_prompt = NULL;
    char           user_buf[1024] = {0};
    size_t         n = 0u;

    /* Only seed once per task; no-op when loop/agent context is not ready. */
    if (ctx == NULL || ctx->task_loaded || ctx->loop == NULL || ctx->agent_name == NULL) {
        return 0;
    }

    memset(&msg, 0, sizeof(msg));
    if (lib_loop_pop(ctx->loop, ctx->agent_name, &msg) != LIB_LOOP_OK) {
        return 0;
    }

    /* Normalize payload into a NUL-terminated target string and always release msg resources. */
    if (msg.payload != NULL && msg.len > 0u) {
        n = (msg.len < sizeof(ctx->target) - 1u) ? msg.len : (sizeof(ctx->target) - 1u);
        memcpy(ctx->target, msg.payload, n);
    }
    ctx->target[n] = '\0';
    pentest_trim_str(ctx->target);
    lib_loop_msg_cleanup(&msg);

    /* Ignore empty or whitespace-only payloads so invalid tasks do not pollute history. */
    if (ctx->target[0] == '\0') {
        return 0;
    }

    sys_prompt = pt_build_sys_prompt(ctx);
    if (lib_unlikely(sys_prompt == NULL)) {
        return -1;
    }

    (void)snprintf(user_buf, sizeof(user_buf),
                   "Target input: %s\nAuthorized scope: %s",
                   ctx->target,
                   ctx->allowed_scope ? ctx->allowed_scope : "");

    /* Seed system and user prompts atomically; fail before marking task_loaded on OOM. */
    if (pentest_add_msg(ctx, LIB_LLM_ROLE_SYSTEM, sys_prompt, NULL, NULL, NULL, 0u) != 0 ||
        pentest_add_msg(ctx, LIB_LLM_ROLE_USER, user_buf, NULL, NULL, NULL, 0u) != 0) {
        free(sys_prompt);
        return -1;
    }

    free(sys_prompt);
    ctx->task_loaded = 1;
    return 0;
}

/**
 * Agent LLM turn callback advancing conversation state and capturing tool calls
 * or the final report.
 */
/**
 * Agent LLM turn callback advancing conversation state and capturing tool calls
 * or the final report.
 */
static lib_agent_err_t pentest_on_llm(void                  *user_ctx,
                                      const char            *agent_name,
                                      size_t                 step_idx,
                                      lib_agent_turn_kind_t *out_kind)
{
    pt_ctx_t           *ctx     = (pt_ctx_t *)user_ctx;
    lib_llm_tool_def_t *defs    = NULL;
    size_t              def_cnt = 0u;
    lib_llm_res_t       res;
    lib_tool_err_t      trc     = LIB_TOOL_OK;
    lib_llm_err_t       lrc     = LIB_LLM_OK;

    (void)agent_name;
    (void)step_idx;

    memset(&res, 0, sizeof(res));

    if (lib_unlikely(ctx == NULL || ctx->llm == NULL ||
                     ctx->tools == NULL || out_kind == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "pentest_on_llm received NULL pointer");
        return LIB_AGENT_ERR_ARG;
    }

    /* Discard stale pending tool calls from any interrupted prior turn. */
    if (ctx->pending_calls != NULL) {
        pentest_free_calls(ctx->pending_calls, ctx->pending_cnt);
        ctx->pending_calls = NULL;
        ctx->pending_cnt   = 0u;
    }

    if (lib_unlikely(pt_seed_task_if_needed(ctx) != 0)) {
        return LIB_AGENT_ERR_MEM;
    }

    /* No active task or already finalized: return FINAL without invoking LLM. */
    if (!ctx->task_loaded || ctx->finalized || ctx->hist_cnt == 0u) {
        *out_kind = LIB_AGENT_TURN_FINAL;
        return LIB_AGENT_OK;
    }

    trc = lib_tool_llm_defs(ctx->tools, &defs, &def_cnt);
    if (lib_unlikely(trc != LIB_TOOL_OK)) {
        return LIB_AGENT_ERR_LLM;
    }

    /* Borrow ctx->history directly; system/skill prompts were seeded into history. */
    lrc = lib_llm_chat(ctx->llm, ctx->history, ctx->hist_cnt, defs, def_cnt, &res);
    lib_tool_free_defs(defs, def_cnt);

    if (lib_unlikely(lrc != LIB_LLM_OK)) {
        lib_llm_free_res(&res);
        return LIB_AGENT_ERR_LLM;
    }

    /* Tool turn: record assistant message and queue calls for pentest_on_tools. */
    if (res.tool_calls != NULL && res.tool_count > 0u) {
        lib_llm_tool_call_t *dup = pentest_dup_calls(res.tool_calls, res.tool_count);
        if (lib_unlikely(dup == NULL)) {
            lib_llm_free_res(&res);
            return LIB_AGENT_ERR_MEM;
        }

        if (lib_unlikely(pentest_add_msg(ctx, LIB_LLM_ROLE_ASSISTANT, res.text,
                                         NULL, NULL, res.tool_calls,
                                         res.tool_count) != 0)) {
            pentest_free_calls(dup, res.tool_count);
            lib_llm_free_res(&res);
            return LIB_AGENT_ERR_MEM;
        }

        ctx->pending_calls = dup;
        ctx->pending_cnt   = res.tool_count;
        lib_llm_free_res(&res);
        *out_kind = LIB_AGENT_TURN_TOOLS;
        return LIB_AGENT_OK;
    }

    /* Final turn: persist report, append assistant response, and hand off if configured. */
    if (res.text != NULL) {
        (void)snprintf(ctx->final_report, sizeof(ctx->final_report), "%s", res.text);
        if (lib_unlikely(pentest_add_msg(ctx, LIB_LLM_ROLE_ASSISTANT, res.text,
                                         NULL, NULL, NULL, 0u) != 0)) {
            lib_llm_free_res(&res);
            return LIB_AGENT_ERR_MEM;
        }
        if (ctx->loop != NULL && ctx->next_agent != NULL && ctx->next_agent[0] != '\0') {
            /* Best-effort downstream handoff; do not fail final report on send error. */
            (void)lib_loop_send(ctx->loop, ctx->agent_name, ctx->next_agent,
                                LIB_LOOP_MSG_HANDOFF, ctx->final_report,
                                strlen(ctx->final_report), 1, NULL);
        }
    }

    lib_llm_free_res(&res);
    ctx->finalized = 1;
    *out_kind = LIB_AGENT_TURN_FINAL;
    return LIB_AGENT_OK;
}

/**
 * Agent tool callback executing queued tool calls through lib_tool_reg_t.
 */
static lib_agent_err_t pentest_on_tools(void       *user_ctx,
                                        const char *agent_name,
                                        size_t      step_idx,
                                        size_t     *out_calls,
                                        size_t     *out_errors)
{
    pt_ctx_t *ctx    = (pt_ctx_t *)user_ctx;
    size_t             i      = 0u;
    size_t             calls  = 0u;
    size_t             errors = 0u;

    (void)agent_name;
    (void)step_idx;

    if (lib_unlikely(ctx == NULL || ctx->tools == NULL ||
                     out_calls == NULL || out_errors == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_AGENT, LIB_ERR_INVALID_ARG,
                         "pentest_on_tools received NULL pointer");
        return LIB_AGENT_ERR_ARG;
    }

    for (i = 0u; i < ctx->pending_cnt; i++) {
        lib_tool_res_t t_res;
        lib_tool_err_t trc     = LIB_TOOL_OK;
        const char    *content = "{\"error\":\"empty tool result\"}";

        memset(&t_res, 0, sizeof(t_res));
        trc = lib_tool_exec_call(ctx->tools, &ctx->pending_calls[i], ctx, &t_res);
        calls++;

        if (lib_unlikely(trc != LIB_TOOL_OK || t_res.is_error)) {
            errors++;
        }
        if (t_res.content != NULL && t_res.content[0] != '\0') {
            content = t_res.content;
        }

        if (lib_unlikely(pentest_add_msg(ctx, LIB_LLM_ROLE_TOOL, content,
                                         ctx->pending_calls[i].id,
                                         ctx->pending_calls[i].name,
                                         NULL, 0u) != 0)) {
            lib_tool_res_reset(&t_res);
            pentest_free_calls(ctx->pending_calls, ctx->pending_cnt);
            ctx->pending_calls = NULL;
            ctx->pending_cnt   = 0u;
            return LIB_AGENT_ERR_MEM;
        }
        lib_tool_res_reset(&t_res);
    }

    pentest_free_calls(ctx->pending_calls, ctx->pending_cnt);
    ctx->pending_calls = NULL;
    ctx->pending_cnt   = 0u;

    *out_calls  = calls;
    *out_errors = errors;
    return LIB_AGENT_OK;
}

/**
 * Step telemetry callback logging agent transitions.
 */
static int pentest_on_step(void                        *user_ctx,
                           const char                  *agent_name,
                           const lib_agent_step_info_t *info)
{
    (void)user_ctx;

    if (info != NULL) {
        (void)printf("[%s] step=%zu state=%s calls=%zu errs=%zu\n",
                     agent_name != NULL ? agent_name : "pentest_agent",
                     info->step_idx,
                     lib_agent_state_str(info->state),
                     info->tool_calls,
                     info->tool_errors);
    }
    return 0;
}

/**
 * Bridge callback invoking a remote MCP tool via lib_mcp and filling lib_tool_res_t.
 */
static lib_tool_err_t pentest_mcp_tool_cb(const lib_tool_call_t *call,
                                          void                  *tool_ctx,
                                          lib_tool_res_t        *out_res)
{
    pt_mcp_call_ctx_t *mctx = (pt_mcp_call_ctx_t *)tool_ctx;
    lib_mcp_res_t           mres;
    lib_mcp_err_t           mrc  = LIB_MCP_OK;
    const char             *args = "{}";
    const char             *body = "";
    int                     oom  = 0;

    if (lib_unlikely(mctx == NULL || mctx->mcp == NULL ||
                     mctx->tool_name == NULL || out_res == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_INVALID_ARG,
                         "invalid arguments in pentest_mcp_tool_cb");
        return LIB_TOOL_ERR_ARG;
    }

    if (call != NULL && call->args_json != NULL && call->args_json[0] != '\0') {
        args = call->args_json;
    }

    memset(&mres, 0, sizeof(mres));
    memset(out_res, 0, sizeof(*out_res));
    
    mrc = lib_mcp_call(mctx->mcp, mctx->tool_name, args, &mres);
    if (lib_unlikely(mrc != LIB_MCP_OK)) {
        lib_mcp_free_res(&mres); /* 按 lib_mcp.h 中 mres 释放函数名核对 */
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_INTERNAL,
                         "lib_mcp_call failed");
        return LIB_TOOL_ERR_EXEC;
    }

    if (mres.text != NULL && mres.text[0] != '\0') {
        body = mres.text;
    } else if (mres.raw_json != NULL) {
        body = mres.raw_json;
    }

    out_res->is_error = mres.is_error ? 1 : 0;
    out_res->content  = lib_strdup_ex(body, &oom);
    lib_mcp_free_res(&mres); /* 按 lib_mcp.h 中 mres 释放函数名核对 */

    if (lib_unlikely(oom || out_res->content == NULL)) {
        return LIB_TOOL_ERR_MEM;
    }

    return LIB_TOOL_OK;
}

/**
 * Register discovered MCP tools into ctx->tools with optional config overrides.
 */
static int pentest_register_mcp_tools(pt_ctx_t *ctx,
                                      const lib_cfg_t   *cfg)
{
    size_t i   = 0u;
    int    oom = 0;

    if (ctx == NULL || ctx->tools == NULL || ctx->mcp == NULL ||
        ctx->mcp_tools == NULL || ctx->mcp_tool_cnt == 0u) {
        return 0;
    }

    ctx->mcp_call_ctxs = (pt_mcp_call_ctx_t *)calloc(
        ctx->mcp_tool_cnt, sizeof(*ctx->mcp_call_ctxs));
    if (lib_unlikely(ctx->mcp_call_ctxs == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_NOMEM,
                         "failed to allocate MCP tool contexts");
        return -1;
    }

    for (i = 0u; i < ctx->mcp_tool_cnt; i++) {
        const lib_mcp_tool_t          *mt = &ctx->mcp_tools[i];
        const lib_cfg_tool_override_t *ov = NULL;
        lib_tool_spec_t                spec;

        if (mt->name == NULL || mt->name[0] == '\0') {
            continue;
        }

        ctx->mcp_call_ctxs[i].mcp       = ctx->mcp;
        ctx->mcp_call_ctxs[i].tool_name = lib_strdup_ex(mt->name, &oom);
        if (lib_unlikely(oom || ctx->mcp_call_ctxs[i].tool_name == NULL)) {
            return -1;
        }

        memset(&spec, 0, sizeof(spec));
        spec.name        = mt->name;
        spec.desc        = (mt->description != NULL && mt->description[0] != '\0')
                               ? mt->description
                               : "Kali sandbox MCP tool";
        spec.schema_json = (mt->schema_json != NULL && mt->schema_json[0] != '\0')
                               ? mt->schema_json
                               : "{\"type\":\"object\",\"properties\":{}}";
        spec.tag         = "mcp";
        spec.enabled     = 1;
        spec.fn          = pentest_mcp_tool_cb;
        spec.tool_ctx    = &ctx->mcp_call_ctxs[i];

        ov = lib_cfg_find_tool_override(cfg, spec.name);
        if (ov != NULL) {
            if (ov->desc != NULL && ov->desc[0] != '\0') {
                spec.desc = ov->desc;
            }
            if (ov->tag != NULL && ov->tag[0] != '\0') {
                spec.tag = ov->tag;
            }
            if (ov->has_enabled) {
                spec.enabled = ov->enabled;
            }
        }

        if (lib_unlikely(lib_tool_add(ctx->tools, &spec) != LIB_TOOL_OK)) {
            lib_err_emit_msg(LIB_ERR_DOM_TOOL, LIB_ERR_STATE,
                             "failed to register MCP tool");
            return -1;
        }
    }

    return 0;
}

/**
 * Register built-in tools and MCP tools into ctx->tools.
 */
static int pentest_register_tools(pt_ctx_t *ctx,
                                  const lib_cfg_t   *cfg)
{
    // lib_tool_spec_t                tspec;
    // const lib_cfg_tool_override_t *ov = NULL;

    // if (ctx == NULL || ctx->tools == NULL || ctx->exec == NULL || cfg == NULL) {
    //     return -1;
    // }

    // memset(&tspec, 0, sizeof(tspec));
    // tspec.name        = "sandbox_exec";
    // tspec.desc        = "Execute an authorized command inside the isolated Docker pentest sandbox";
    // tspec.schema_json =
    //     "{"
    //       "\"type\":\"object\","
    //       "\"properties\":{"
    //         "\"target\":{\"type\":\"string\",\"description\":\"Authorized primary target (IP, CIDR, hostname, or URL) within allowed scope\"},"
    //         "\"argv\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Optional command argument list (preferred over raw cmd to avoid shell quoting issues), e.g. [\\\"nmap\\\",\\\"-sV\\\",\\\"<target>\\\"]\"},"
    //         "\"cmd\":{\"type\":\"string\",\"description\":\"Shell command to run in sandbox when compound/pipe/redirection is needed\"}"
    //       "},"
    //       "\"required\":[\"target\"]"
    //     "}";
    // tspec.tag         = "pentest";
    // tspec.enabled     = 1;
    // tspec.fn          = lib_exec_tool_sandbox_exec;
    // tspec.tool_ctx    = ctx->exec;

    // ov = lib_cfg_find_tool_override(cfg, tspec.name);
    // if (ov != NULL) {
    //     if (ov->desc != NULL && ov->desc[0] != '\0') {
    //         tspec.desc = ov->desc;
    //     }
    //     if (ov->tag != NULL && ov->tag[0] != '\0') {
    //         tspec.tag = ov->tag;
    //     }
    //     if (ov->has_enabled) {
    //         tspec.enabled = ov->enabled;
    //     }
    // }

    // if (lib_unlikely(lib_tool_add(ctx->tools, &tspec) != LIB_TOOL_OK)) {
    //     return -1;
    // }

    return pentest_register_mcp_tools(ctx, cfg);
}

/**
 * Tear down agent, loop, tool registry, MCP session, sandbox executor,
 * LLM, HTTP handles, and configuration memory in reverse dependency order.
 */
static void pentest_teardown(pt_ctx_t *ctx,
                             lib_agent_t       *agent,
                             lib_cfg_t         *cfg)
{
    if (agent != NULL) {
        lib_agent_free(agent);
    }
    if (ctx != NULL) {
        pentest_reset_run_state(ctx);
        if (ctx->loop != NULL) {
            lib_loop_free(ctx->loop);
            ctx->loop   = NULL;
        }
        if (ctx->tools != NULL) {
            lib_tool_free(ctx->tools);
            ctx->tools = NULL;
        }
        if (ctx->mcp_call_ctxs != NULL) {
            size_t i = 0u;
            for (i = 0u; i < ctx->mcp_tool_cnt; i++) {
                free(ctx->mcp_call_ctxs[i].tool_name);
            }
            free(ctx->mcp_call_ctxs);
            ctx->mcp_call_ctxs = NULL;
        }
        if (ctx->mcp_tools != NULL) {
            lib_mcp_free_tools(ctx->mcp_tools, ctx->mcp_tool_cnt);
            ctx->mcp_tools    = NULL;
            ctx->mcp_tool_cnt = 0u;
        }
        if (ctx->mcp != NULL) {
            lib_mcp_close(ctx->mcp);
            ctx->mcp = NULL;
        }
        if (ctx->exec != NULL) {
            lib_exec_free(ctx->exec);
            ctx->exec = NULL;
        }
        if (ctx->llm != NULL) {
            lib_llm_close(ctx->llm);
            ctx->llm = NULL;
        }
        if (ctx->http != NULL) {
            lib_http_close(ctx->http);
            ctx->http = NULL;
        }
        if (ctx->skills != NULL) {
            lib_skill_free(ctx->skills);
            ctx->skills = NULL;
        }
    }
    lib_cfg_free(cfg);
}

/**
 * Ensure the Kali sandbox container is running and its local HTTP MCP API
 * listener on 127.0.0.1:5000 is started.
 *
 * @return 0 on success, or -1 on command execution failure.
 */
static int pentest_sandbox_ready(bool force_build)
{
    int rc = 0;
    /**
     * Check if the "kali-sandbox" container is running. 
     * If not, build the "kali-slim" image and start the container.
     */
    char *const inspect_argv[] = {
        "docker", "inspect", "--format", "{{.State.Running}}", "kali-sandbox", NULL
    };
    rc = lib_exec_argv(inspect_argv);

    if (rc != 0 || force_build) {
        /**
         * If the container is not running or force_build is true, 
         * remove the existing container (if any),
         * build the "kali-slim" image, and start a new "kali-sandbox" 
         * container in detached mode with "sleep infinity" to keep it running.
         */
        if (rc == 0 && force_build) {
            char *const rm_argv[] = {
                "docker", "rm", 
                "-f", "kali-sandbox", 
                NULL 
            };
            if (lib_unlikely(lib_exec_argv(rm_argv) != 0)) {
                lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INTERNAL,
                                "failed to rm kali-sandbox container");
                return -1;
            }
        }
        
        char *const build_argv[] = {
            "docker", "build",
            "-f", "./Dockerfile",
            "-t", "kali-slim:latest",
            ".",
            NULL
        };
        if (lib_unlikely(lib_exec_argv(build_argv) != 0)) {
            lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INTERNAL,
                             "failed to build kali-slim image");
            return -1;
        }

        char *const run_argv[] = {
            "docker", "run", "-d",
            "--name", "kali-sandbox",
            "kali-slim:latest",
            "sleep", "infinity",
            NULL
        };
        if (lib_unlikely(lib_exec_argv(run_argv) != 0)) {
            lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INTERNAL,
                             "failed to start kali-sandbox container");
            return -1;
        }
    }

    /**
     * Check if the MCP API is running inside the "kali-sandbox" container.
     * If not, start the "kali-server-mcp" process in the background.
     * The command uses curl to check the HTTP status code of the MCP API endpoint.
     */
    char *const start_api_argv[] = {
        "docker", "exec", "-d", "kali-sandbox",
        "sh", "-c",
        "curl -s -o /dev/null -w '%{http_code}' http://127.0.0.1:5000/ | grep -qE '^[2345]' || "
        "exec kali-server-mcp --ip 127.0.0.1 --port 5000 >/tmp/kali-mcp-api.log 2>&1",
        NULL
    };
    if (lib_unlikely(lib_exec_argv(start_api_argv) != 0)) {
        lib_err_emit_msg(LIB_ERR_DOM_LLM, LIB_ERR_INTERNAL,
                         "failed to ensure kali-server-mcp API is running");
        return -1;
    }

    return 0;
}

/**
 * Open the stdio MCP client bridged into the Kali sandbox container and fetch
 * its advertised tool list into the application context.
 *
 * @param[in,out] ctx Application context receiving mcp handle and tool list.
 * @return            0 on success, or -1 on failure.
 */
static int pentest_open_mcp(pt_ctx_t *ctx)
{
    static const char *const mcp_argv[] = {
        "docker", "exec", "-i", "kali-sandbox",
        "mcp-server", "--server", "http://127.0.0.1:5000", "--timeout", "300",
        NULL
    };
    lib_mcp_cfg_t mcfg;

    if (lib_unlikely(ctx == NULL)) {
        return -1;
    }

    memset(&mcfg, 0, sizeof(mcfg));
    mcfg.cmd         = "docker";
    mcfg.argv        = mcp_argv;
    mcfg.envp        = NULL;
    mcfg.timeout_ms  = 310000;
    mcfg.max_line_sz = 4u * 1024u * 1024u;

    ctx->mcp = lib_mcp_open(&mcfg);
    if (lib_unlikely(ctx->mcp == NULL)) {
        return -1;
    }

    /**
     * Fetch the list of available tools from the MCP server and store them in ctx->mcp_tools.
     */
    if (lib_unlikely(lib_mcp_tools(ctx->mcp, &ctx->mcp_tools, &ctx->mcp_tool_cnt) != LIB_MCP_OK)) {
        return -1;
    }

    return 0;
}

static int pentest_init_skills(const lib_skill_cfg_t *scfg, lib_skill_reg_t **out_reg)
{
    lib_skill_reg_t *reg        = NULL;
    lib_skill_err_t  rc         = LIB_SKILL_OK;
    size_t           loaded_cnt = 0u;

    if (lib_unlikely(out_reg == NULL)) {
        return -1;
    }

    *out_reg = NULL;

    reg = lib_skill_new();
    if (lib_unlikely(reg == NULL)) {
        return -1;
    }

    /* Register built-in skills here via lib_skill_add() if needed */
    rc = lib_skill_load_dir(reg, scfg, &loaded_cnt);
    if (lib_unlikely(rc != LIB_SKILL_OK)) {
        lib_skill_free(reg);
        return -1;
    }

    *out_reg = reg;
    return 0;
}

/**
 * Parse CLI flags (-c/--config, -t/--target, -h/--help) and optional positional target.
 *
 * @param[in]  argc      Argument count.
 * @param[in]  argv      Argument vector.
 * @param[out] cfg_path  Config file path when -c/--config is passed.
 * @param[out] target    Target string when -t/--target or positional arg is passed.
 * @param[out] help_out  Set to 1 when -h/--help is requested.
 * @return               0 on valid parse, or -1 on invalid option/argument.
 */
static int pentest_parse_args(int           argc,
                              char        **argv,
                              const char  **cfg_path,
                              const char  **target,
                              bool         *install_out,
                              int          *help_out)
{
    static const struct option long_opts[] = {
        { "config", required_argument, NULL, 'c' },
        { "target", required_argument, NULL, 't' },
        { "install", no_argument,      NULL, 'i' },
        { "help",   no_argument,       NULL, 'h' },
        { NULL,     0,                 NULL, 0   }
    };
    const char *opt_target = NULL;
    int         opt        = 0;

    if (lib_unlikely(argv == NULL || cfg_path == NULL ||
                     target == NULL || help_out == NULL)) {
        return -1;
    }

    *cfg_path = NULL;
    *target   = NULL;
    *help_out = 0;

    opterr = 0;
    while ((opt = getopt_long(argc, argv, "c:t:ih", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'c':
            if (optarg == NULL || optarg[0] == '\0') {
                (void)fprintf(stderr, "error: option '-c' requires a non-empty path\n");
                pentest_print_usage(argv[0]);
                return -1;
            }
            *cfg_path = optarg;
            break;
        case 't':
            if (optarg == NULL || optarg[0] == '\0') {
                (void)fprintf(stderr, "error: option '-t' requires a non-empty target\n");
                pentest_print_usage(argv[0]);
                return -1;
            }
            opt_target = optarg;
            break;
        case 'h':
            *help_out = 1;
            return 0;
        case 'i':
            if (install_out != NULL) {
                *install_out = true;
            }
            break;
        case '?':
        default:
            if (optopt != 0) {
                (void)fprintf(stderr, "error: invalid option or missing argument for '-%c'\n",
                              optopt);
            } else {
                (void)fprintf(stderr, "error: invalid or unknown option\n");
            }
            pentest_print_usage(argv[0]);
            return -1;
        }
    }

    if (optind < argc && argv[optind] != NULL) {
        if (argv[optind][0] == '\0') {
            (void)fprintf(stderr, "error: positional target must not be empty\n");
            pentest_print_usage(argv[0]);
            return -1;
        }
        *target = argv[optind];
    } else if (opt_target != NULL) {
        *target = opt_target;
    }

    return 0;
}

int main(int argc, char **argv)
{
    

    pt_ctx_t ctx;
    lib_cfg_t         cfg;
    lib_mcp_cfg_t     mcfg;
    lib_agent_t      *agent         = NULL;
    lib_agent_ops_t   aops;
    lib_loop_ops_t    loop_ops;
    lib_cfg_err_t     crc           = LIB_CFG_OK;
    lib_loop_err_t    lrc           = LIB_LOOP_OK;
    const char       *cfg_path      = NULL;
    const char       *target        = NULL;
    int               help_req      = 0;
    bool              install_req   = false;
    int               rc            = 1;

    memset(&ctx, 0, sizeof(ctx));
    memset(&cfg, 0, sizeof(cfg));
    memset(&mcfg, 0, sizeof(mcfg));
    memset(&aops, 0, sizeof(aops));
    memset(&loop_ops, 0, sizeof(loop_ops));

    if (pentest_parse_args(argc, argv, &cfg_path, &target, &install_req, &help_req) != 0) {
        return 1;
    }
    if (help_req) {
        pentest_print_usage(argv[0]);
        return 0;
    }

    lib_err_set_log_sink(pentest_err_sink, NULL);

    if (lib_likely(cfg_path != NULL)) {
        crc = lib_cfg_load_file(cfg_path, &cfg);
        if (lib_unlikely(crc != LIB_CFG_OK)) {
            (void)fprintf(stderr, "error: failed to load config '%s' (%d)\n",
                          cfg_path, (int)crc);
            return 1;
        }
    } else {
        crc = lib_cfg_init_defaults(&cfg);
        if (lib_unlikely(crc != LIB_CFG_OK)) {
            (void)fprintf(stderr, "error: failed to initialize default config (%d)\n",
                          (int)crc);
            return 1;
        }
    }

    if (target == NULL) {
        target = (cfg.exec.allowed_scope != NULL && cfg.exec.allowed_scope[0] != '\0')
                     ? cfg.exec.allowed_scope
                     : "127.0.0.1";
    }

    ctx.agent_name    = cfg.agent.name;
    ctx.role_tag      = cfg.agent.role_tag;
    ctx.next_agent    = cfg.next_agent;
    ctx.allowed_scope = cfg.exec.allowed_scope;

    /* Ensure the Kali sandbox container and 
     * local 127.0.0.1:5000 HTTP MCP API are running */
    if (lib_unlikely(pentest_sandbox_ready(install_req) != 0)) {
        goto cleanup;
    }

    /**
     * Open the stdio MCP client bridged into the Kali sandbox container.
     * This will allow the agent to discover and invoke registered MCP tools.
     */
    if (lib_unlikely(pentest_open_mcp(&ctx) != 0)) {
        goto cleanup;
    }

    ctx.http = lib_http_open(&cfg.http);
    if (lib_unlikely(ctx.http == NULL)) {
        goto cleanup;
    }

    cfg.llm.io.post = pentest_llm_post_cb;
    cfg.llm.io.ctx  = ctx.http;
    ctx.llm = lib_llm_open(&cfg.llm);
    if (lib_unlikely(ctx.llm == NULL)) {
        goto cleanup;
    }

    ctx.exec = lib_exec_new(&cfg.exec);
    if (lib_unlikely(ctx.exec == NULL)) {
        goto cleanup;
    }

    ctx.tools = lib_tool_new();
    if (lib_unlikely(ctx.tools == NULL)) {
        goto cleanup;
    }
    if (lib_unlikely(pentest_register_tools(&ctx, &cfg) != 0)) {
        goto cleanup;
    }

    /**
     * Initialize the skill registry and load any built-in or configured skills.
     * This allows the agent to have specialized capabilities for penetration testing.
     */
    if (lib_unlikely(pentest_init_skills(&cfg.skill, &ctx.skills) != 0)) {
        goto cleanup;
    }

    cfg.loop.shared_ctx = &ctx;
    cfg.loop.user_ctx   = &ctx;
    cfg.loop.skills     = ctx.skills;
    ctx.loop = lib_loop_new(&cfg.loop, &loop_ops);
    if (lib_unlikely(ctx.loop == NULL)) {
        goto cleanup;
    }

    cfg.agent.user_ctx = &ctx;
    aops.on_llm   = pentest_on_llm;
    aops.on_tools = pentest_on_tools;
    aops.on_step  = pentest_on_step;

    agent = lib_agent_new(&cfg.agent, &aops);
    if (lib_unlikely(agent == NULL)) {
        goto cleanup;
    }

    if (lib_unlikely(lib_loop_attach(ctx.loop, agent, 1, NULL) != LIB_LOOP_OK)) {
        goto cleanup;
    }

    if (lib_unlikely(lib_loop_send(ctx.loop, "orchestrator", ctx.agent_name,
                                   LIB_LOOP_MSG_TASK, target, strlen(target),
                                   1, NULL) != LIB_LOOP_OK)) {
        goto cleanup;
    }

    lrc = lib_loop_run(ctx.loop, NULL);
    (void)printf("loop finished: rc=%d agent_state=%s\n",
                 (int)lrc, lib_agent_state_str(lib_agent_state(agent)));
    if (ctx.final_report[0] != '\0') {
        (void)printf("\n=== Pentest Report ===\n%s\n", ctx.final_report);
    }
    rc = (lrc == LIB_LOOP_OK) ? 0 : 1;

cleanup:
    pentest_teardown(&ctx, agent, &cfg);
    return rc;
}