/**
 * Copyright (c) 2026 yanrbts
 *
 * Production-grade synchronous HTTP client built on Mongoose.
 */
#include "lib_http.h"
#include "lib_error.h"
#include "mongoose.h"
#include "util.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define HTTP_DEFAULT_TIMEOUT_MS   10000
#define HTTP_DEFAULT_MAX_RESP_SZ  (16u * 1024u * 1024u)
#define HTTP_DEFAULT_MAX_HDR_CNT  64u
#define HTTP_DEFAULT_POLL_STEP_MS 20
#define HTTP_RECV_SLACK_BYTES     8192u

struct lib_http_ctx {
    int         timeout_ms;
    size_t      max_resp_sz;
    size_t      max_hdr_cnt;
    int         poll_step_ms;
    const char *ca_path;         /**< Optional CA bundle path for TLS verification; NULL uses system/default */
    int         tls_skip_verify; /**< Non-zero to skip peer certificate verification (testing only) */
};

typedef struct http_run_state {
    const lib_http_ctx_t *ctx;
    const lib_http_req_t *req;
    lib_http_res_t       *out;

    struct mg_connection *conn;
    int64_t               deadline_ms;
    size_t                max_resp_sz;
    size_t                max_hdr_cnt;

    int                   req_sent;
    int                   msg_done;
    int                   failed;
    lib_http_err_t        err_code;
    char                  err_msg[256];
} http_run_state_t;

static void http_fail(http_run_state_t *st, lib_http_err_t code, const char *fmt, ...)
{
    va_list ap;

    if (st == NULL) {
        return;
    }
    if (!st->failed) {
        st->failed   = 1;
        st->err_code = code;
        va_start(ap, fmt);
        (void)vsnprintf(st->err_msg, sizeof(st->err_msg), fmt, ap);
        va_end(ap);
    }
    st->msg_done = 1;
    if (st->conn != NULL) {
        st->conn->is_closing = 1;
    }
}

/* Reject CR/LF/NUL/control chars to prevent header/request-line injection. */
static int http_has_unsafe_ctl(const char *s, int allow_space_tab)
{
    const unsigned char *p;

    if (s == NULL) {
        return 1;
    }
    for (p = (const unsigned char *)s; *p != '\0'; p++) {
        if (*p == '\r' || *p == '\n') {
            return 1;
        }
        if (*p < 0x20u || *p == 0x7fu) {
            if (allow_space_tab && (*p == ' ' || *p == '\t')) {
                continue;
            }
            return 1;
        }
    }
    return 0;
}

static int http_valid_method(const char *m)
{
    const unsigned char *p;

    if (m == NULL || m[0] == '\0') {
        return 0;
    }
    for (p = (const unsigned char *)m; *p != '\0'; p++) {
        /* RFC 9110 token characters */
        if (isalnum((int)*p) || strchr("!#$%&'*+-.^_`|~", (int)*p) != NULL) {
            continue;
        }
        return 0;
    }
    return 1;
}

static int http_valid_url(const char *url)
{
    const char *scheme_end;
    const char *host_start;

    if (url == NULL || url[0] == '\0' || http_has_unsafe_ctl(url, 0)) {
        return 0;
    }
    scheme_end = strstr(url, "://");
    if (scheme_end == NULL) {
        return 0;
    }
    host_start = scheme_end + 3u;
    if (*host_start == '\0' || *host_start == '/' ||
        *host_start == '?' || *host_start == '#') {
        return 0;
    }
    return 1;
}

static int http_validate_req(const lib_http_req_t *req)
{
    size_t i;

    if (lib_unlikely(!http_valid_method(req->method))) {
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG, "invalid or unsafe HTTP method");
        return -1;
    }
    if (lib_unlikely(!http_valid_url(req->url))) {
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG, "invalid or unsafe URL");
        return -1;
    }
    if (lib_unlikely(req->header_num > 0u && req->headers == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG,
                         "headers is NULL while header_num > 0");
        return -1;
    }
    if (lib_unlikely(req->body_len > 0u && req->body == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG,
                         "body is NULL while body_len > 0");
        return -1;
    }
    for (i = 0; i < req->header_num; i++) {
        const char *hn = req->headers[i].name;
        const char *hv = req->headers[i].value;
        if (lib_unlikely(hn == NULL || hn[0] == '\0' || hv == NULL)) {
            lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG,
                             "header name/value must not be NULL or empty");
            return -1;
        }
        if (lib_unlikely(http_has_unsafe_ctl(hn, 0) || http_has_unsafe_ctl(hv, 1))) {
            lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG,
                             "header name or value contains illegal control chars");
            return -1;
        }
    }
    return 0;
}

static int http_store_body(http_run_state_t *st, const char *data, size_t len)
{
    char *buf;

    if (len > st->max_resp_sz) {
        http_fail(st, LIB_HTTP_ERR_SIZE,
                  "response body (%zu bytes) exceeds max_resp_sz (%zu)",
                  len, st->max_resp_sz);
        return -1;
    }

    buf = (char *)malloc(len + 1u);
    if (buf == NULL) {
        http_fail(st, LIB_HTTP_ERR_NOMEM, "failed to allocate %zu bytes for response body",
                  len + 1u);
        return -1;
    }

    if (len > 0u && data != NULL) {
        memcpy(buf, data, len);
    }
    buf[len] = '\0';

    free(st->out->body);
    st->out->body     = buf;
    st->out->body_len = len;
    return 0;
}

static void http_free_header_array(lib_http_header_t *arr, size_t count)
{
    size_t i;

    if (arr == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        free((void *)arr[i].name);
        free((void *)arr[i].value);
    }
    free(arr);
}

static int http_store_headers(http_run_state_t *st, const struct mg_http_message *hm)
{
    lib_http_header_t *arr;
    size_t             cap_cnt = 0u;
    size_t             stored  = 0u;
    int                i;

    /**
     * Count the number of headers in the Mongoose message, up to the configured maximum.
     * Stop counting when we hit a header with an empty name, which indicates the end of
     * the headers array. We also ensure we don't exceed MG_MAX_HTTP_HEADERS, which is
     * the maximum number of headers Mongoose can parse.
     */
    while (cap_cnt < st->max_hdr_cnt && (int)cap_cnt < MG_MAX_HTTP_HEADERS) {
        if (hm->headers[cap_cnt].name.len == 0u) {
            break;
        }
        cap_cnt++;
    }

    if (cap_cnt == 0u) {
        st->out->headers    = NULL;
        st->out->header_num = 0u;
        return 0;
    }

    arr = (lib_http_header_t *)calloc(cap_cnt, sizeof(lib_http_header_t));
    if (arr == NULL) {
        http_fail(st, LIB_HTTP_ERR_NOMEM, "failed to allocate response headers");
        return -1;
    }

    for (i = 0; i < (int)cap_cnt; i++) {
        const struct mg_str *hn = &hm->headers[i].name;
        const struct mg_str *hv = &hm->headers[i].value;
        char *k = lib_strndup_ex(hn->buf, hn->len, NULL);
        char *v = lib_strndup_ex(hv->buf, hv->len, NULL);
        if (k == NULL || v == NULL) {
            free(k);
            free(v);
            http_free_header_array(arr, stored);
            http_fail(st, LIB_HTTP_ERR_NOMEM, "failed to duplicate response header");
            return -1;
        }
        arr[stored].name  = k;
        arr[stored].value = v;
        stored++;
    }

    st->out->headers    = arr;
    st->out->header_num = stored;
    return 0;
}

static int http_needs_content_length(const lib_http_req_t *req)
{
    return (req->body_len > 0u ||
            strcasecmp(req->method, "POST") == 0 ||
            strcasecmp(req->method, "PUT") == 0 ||
            strcasecmp(req->method, "PATCH") == 0);
}

static void http_send_request(struct mg_connection *c, http_run_state_t *st)
{
    const lib_http_req_t *req  = st->req;
    struct mg_str         host = mg_url_host(req->url);
    const char           *uri  = mg_url_uri(req->url);
    int                   has_host = 0;
    int                   has_conn = 0;
    int                   has_clen = 0;
    size_t                i;

    if (uri == NULL || uri[0] == '\0') {
        uri = "/";
    }

    for (i = 0; i < req->header_num; i++) {
        const char *hn = req->headers[i].name;
        if (strcasecmp(hn, "Host") == 0) {
            has_host = 1;
        } else if (strcasecmp(hn, "Connection") == 0) {
            has_conn = 1;
        } else if (strcasecmp(hn, "Content-Length") == 0) {
            has_clen = 1;
        }
    }

    mg_printf(c, "%s %s HTTP/1.1\r\n", req->method, uri);

    if (!has_host && host.len > 0u) {
        mg_printf(c, "Host: %.*s\r\n", (int)host.len, host.buf);
    }
    if (!has_conn) {
        mg_printf(c, "Connection: close\r\n");
    }
    for (i = 0; i < req->header_num; i++) {
        mg_printf(c, "%s: %s\r\n", req->headers[i].name, req->headers[i].value);
    }
    if (!has_clen && http_needs_content_length(req)) {
        mg_printf(c, "Content-Length: %zu\r\n", req->body_len);
    }
    mg_printf(c, "\r\n");

    if (req->body_len > 0u && req->body != NULL) {
        mg_send(c, req->body, req->body_len);
    }

    st->req_sent = 1;
}

static int http_setup_tls(struct mg_connection *c, http_run_state_t *st)
{
#if defined(MG_TLS) && (MG_TLS != MG_TLS_NONE)
    struct mg_str      host = mg_url_host(st->req->url);
    struct mg_tls_opts opts;
    char               sni[256];

    if (host.len == 0u || host.len >= sizeof(sni)) {
        http_fail(st, LIB_HTTP_ERR_ARG, "invalid TLS host length");
        return -1;
    }

    memcpy(sni, host.buf, host.len);
    sni[host.len] = '\0';

    memset(&opts, 0, sizeof(opts));
    opts.name = mg_str(sni);
    if (st->ctx->ca_path != NULL && st->ctx->ca_path[0] != '\0') {
        opts.ca = mg_str(st->ctx->ca_path);
    }
    /* Wire tls_skip_verify when your Mongoose version exposes a skip/CA flag. */
    (void)st->ctx->tls_skip_verify;

    mg_tls_init(c, &opts);
    return 0;
#else
    (void)c;
    http_fail(st, LIB_HTTP_ERR_INIT,
              "HTTPS requested but lib_http was built without TLS backend");
    return -1;
#endif
}

static void http_on_connect(struct mg_connection *c, http_run_state_t *st, void *ev_data)
{
    if (ev_data != NULL) {
        const char *err_s = (const char *)ev_data;
        http_fail(st, LIB_HTTP_ERR_CONNECT, "connect failed: %s",
                  err_s[0] != '\0' ? err_s : "socket error");
        return;
    }

    if (mg_url_is_ssl(st->req->url) && http_setup_tls(c, st) != 0) {
        return;
    }

    http_send_request(c, st);
}

static void http_on_http_msg(struct mg_connection *c, http_run_state_t *st, void *ev_data)
{
    struct mg_http_message *hm = (struct mg_http_message *)ev_data;

    if (hm == NULL) {
        http_fail(st, LIB_HTTP_ERR_PROTO, "empty HTTP message");
        return;
    }

    st->out->status_code = mg_http_status(hm);
    if (http_store_headers(st, hm) != 0 ||
        http_store_body(st, hm->body.buf, hm->body.len) != 0) {
        return;
    }

    st->msg_done  = 1;
    c->is_closing = 1;
}

static void http_ev_handler(struct mg_connection *c, int ev, void *ev_data)
{
    http_run_state_t *st = (http_run_state_t *)c->fn_data;

    if (st == NULL) {
        return;
    }
    if (st->msg_done || st->failed) {
        c->is_closing = 1;
        return;
    }

    switch (ev) {
    case MG_EV_CONNECT:
        http_on_connect(c, st, ev_data);
        break;

    case MG_EV_READ:
        if (c->recv.len > st->max_resp_sz + HTTP_RECV_SLACK_BYTES) {
            http_fail(st, LIB_HTTP_ERR_SIZE,
                      "incoming stream (%zu bytes) exceeds limit",
                      c->recv.len);
        }
        break;

    case MG_EV_HTTP_MSG:
        http_on_http_msg(c, st, ev_data);
        break;

    case MG_EV_ERROR: {
        const char *msg = (const char *)ev_data;
        if (!st->req_sent) {
            http_fail(st, LIB_HTTP_ERR_CONNECT, "network error before request sent: %s",
                      (msg && msg[0]) ? msg : "unknown");
        } else {
            http_fail(st, LIB_HTTP_ERR_RECV, "network error during HTTP exchange: %s",
                      (msg && msg[0]) ? msg : "unknown");
        }
        break;
    }

    case MG_EV_CLOSE:
        st->conn = NULL;
        if (!st->msg_done && !st->failed) {
            if (!st->req_sent) {
                http_fail(st, LIB_HTTP_ERR_CONNECT, "connection closed before request sent");
            } else {
                http_fail(st, LIB_HTTP_ERR_RECV, "connection closed before full HTTP response");
            }
        }
        break;

    default:
        break;
    }
}

lib_http_ctx_t *lib_http_open(const lib_http_cfg_t *cfg)
{
    lib_http_ctx_t *ctx = (lib_http_ctx_t *)calloc(1u, sizeof(*ctx));

    if (ctx == NULL) {
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_NOMEM, "out of memory allocating lib_http_ctx");
        return NULL;
    }

    ctx->timeout_ms   = HTTP_DEFAULT_TIMEOUT_MS;
    ctx->max_resp_sz  = HTTP_DEFAULT_MAX_RESP_SZ;
    ctx->max_hdr_cnt  = HTTP_DEFAULT_MAX_HDR_CNT;
    ctx->poll_step_ms = HTTP_DEFAULT_POLL_STEP_MS;

    if (cfg != NULL) {
        if (cfg->timeout_ms > 0) {
            ctx->timeout_ms = cfg->timeout_ms;
        }
        if (cfg->max_resp_sz > 0u) {
            ctx->max_resp_sz = cfg->max_resp_sz;
        }
        if (cfg->max_hdr_cnt > 0u) {
            ctx->max_hdr_cnt = cfg->max_hdr_cnt;
        }
        if (cfg->poll_step_ms > 0) {
            ctx->poll_step_ms = cfg->poll_step_ms;
        }
        if (cfg->ca_path != NULL) {
            ctx->ca_path = strdup(cfg->ca_path);
            if (ctx->ca_path == NULL) {
                free(ctx);
                lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_NOMEM,
                                 "out of memory duplicating ca_path");
                return NULL;
            }
        }
        ctx->tls_skip_verify = cfg->tls_skip_verify;
    }

    return ctx;
}

void lib_http_close(lib_http_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    free((void *)ctx->ca_path);
    free(ctx);
}

void lib_http_free_res(lib_http_res_t *res)
{
    if (res == NULL) {
        return;
    }
    free(res->body);
    res->body     = NULL;
    res->body_len = 0u;

    http_free_header_array(res->headers, res->header_num);
    res->headers    = NULL;
    res->header_num = 0u;
    res->status_code = 0;
}

lib_http_err_t lib_http_exec(lib_http_ctx_t *ctx,
                             const lib_http_req_t *req,
                             lib_http_res_t *out_res)
{
    int              eff_timeout;
    http_run_state_t st;
    struct mg_mgr    mgr;

    if (lib_unlikely(ctx == NULL || req == NULL || out_res == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG,
                         "ctx, req, and out_res must not be NULL");
        return LIB_HTTP_ERR_ARG;
    }

    memset(out_res, 0, sizeof(*out_res));

    if (lib_unlikely(http_validate_req(req) != 0)) {
        return LIB_HTTP_ERR_ARG;
    }

    eff_timeout = (req->timeout_ms > 0) ? req->timeout_ms : ctx->timeout_ms;
    if (eff_timeout <= 0) {
        eff_timeout = HTTP_DEFAULT_TIMEOUT_MS;
    }

    memset(&st, 0, sizeof(st));
    st.ctx         = ctx;
    st.req         = req;
    st.out         = out_res;
    st.max_resp_sz = ctx->max_resp_sz;
    st.max_hdr_cnt = ctx->max_hdr_cnt;
    st.deadline_ms = lib_mono_ms() + (int64_t)eff_timeout;
    st.err_code    = LIB_HTTP_OK;

    mg_log_set(MG_LL_ERROR);
    mg_mgr_init(&mgr);

    st.conn = mg_http_connect(&mgr, req->url, http_ev_handler, &st);
    if (st.conn == NULL) {
        mg_mgr_free(&mgr);
        lib_http_free_res(out_res);
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_IO, "mg_http_connect failed");
        return LIB_HTTP_ERR_CONNECT;
    }

    while (!st.msg_done && !st.failed) {
        int64_t now_ms  = lib_mono_ms();
        int64_t rem_ms  = st.deadline_ms - now_ms;
        int     step_ms;

        if (rem_ms <= 0) {
            http_fail(&st, LIB_HTTP_ERR_TIMEOUT, "HTTP request timed out after %d ms",
                      eff_timeout);
            mg_mgr_poll(&mgr, 1);
            break;
        }

        step_ms = ctx->poll_step_ms;
        if (rem_ms < (int64_t)step_ms) {
            step_ms = (int)rem_ms;
        }
        if (step_ms < 1) {
            step_ms = 1;
        }
        mg_mgr_poll(&mgr, step_ms);
    }

    mg_mgr_free(&mgr);

    if (st.failed) {
        lib_http_free_res(out_res);
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INTERNAL, "%s", st.err_msg);
        return st.err_code;
    }

    if (!st.msg_done) {
        lib_http_free_res(out_res);
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INTERNAL,
                         "HTTP request ended without complete response");
        return LIB_HTTP_ERR_RECV;
    }

    return LIB_HTTP_OK;
}

lib_http_err_t lib_http_request_json(lib_http_ctx_t *ctx,
                                     const char *method,
                                     const char *url,
                                     const char *bearer_tok,
                                     const char *json_body,
                                     int timeout_ms,
                                     lib_http_res_t *out_res)
{
    lib_http_header_t hdrs[3];
    size_t            hcnt = 0u;
    char              auth_buf[1024];
    const char       *eff_method;
    lib_http_req_t    req;

    if (lib_unlikely(json_body == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG, "json_body must not be NULL");
        return LIB_HTTP_ERR_ARG;
    }

    hdrs[hcnt].name  = "Content-Type";
    hdrs[hcnt].value = "application/json";
    hcnt++;

    hdrs[hcnt].name  = "Accept";
    hdrs[hcnt].value = "application/json";
    hcnt++;

    if (bearer_tok != NULL && bearer_tok[0] != '\0') {
        int n;
        if (http_has_unsafe_ctl(bearer_tok, 0)) {
            lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG,
                             "bearer token contains illegal control chars");
            return LIB_HTTP_ERR_ARG;
        }
        if (strncasecmp(bearer_tok, "Bearer ", 7) == 0) {
            n = snprintf(auth_buf, sizeof(auth_buf), "%s", bearer_tok);
        } else {
            n = snprintf(auth_buf, sizeof(auth_buf), "Bearer %s", bearer_tok);
        }
        if (lib_unlikely(n < 0 || (size_t)n >= sizeof(auth_buf))) {
            lib_err_emit_msg(LIB_ERR_DOM_HTTP, LIB_ERR_INVALID_ARG,
                             "bearer token exceeds header buffer");
            return LIB_HTTP_ERR_ARG;
        }
        hdrs[hcnt].name  = "Authorization";
        hdrs[hcnt].value = auth_buf;
        hcnt++;
    }

    eff_method = (method != NULL && method[0] != '\0') ? method : "POST";

    memset(&req, 0, sizeof(req));
    req.method     = eff_method;
    req.url        = url;
    req.headers    = hdrs;
    req.header_num = hcnt;
    req.body       = json_body;
    req.body_len   = strlen(json_body);
    req.timeout_ms = timeout_ms;

    return lib_http_exec(ctx, &req, out_res);
}

lib_http_err_t lib_http_post_json(lib_http_ctx_t *ctx,
                                    const char *url,
                                    const char *bearer_tok,
                                    const char *json_body,
                                    int timeout_ms,
                                    lib_http_res_t *out_res)
{
    return lib_http_request_json(ctx, "POST", url, bearer_tok, json_body, timeout_ms, out_res);
}

const char *lib_http_strerror(lib_http_err_t err)
{
    switch (err) {
    case LIB_HTTP_OK:          return "ok";
    case LIB_HTTP_ERR_ARG:     return "invalid argument";
    case LIB_HTTP_ERR_INIT:    return "initialization failed";
    case LIB_HTTP_ERR_CONNECT: return "connection failed";
    case LIB_HTTP_ERR_SEND:    return "send failed";
    case LIB_HTTP_ERR_RECV:    return "receive failed";
    case LIB_HTTP_ERR_TIMEOUT: return "request timed out";
    case LIB_HTTP_ERR_SIZE:    return "response size exceeded limit";
    case LIB_HTTP_ERR_PROTO:   return "HTTP protocol error";
    case LIB_HTTP_ERR_NOMEM:   return "out of memory";
    default:                   return "unknown error";
    }
}