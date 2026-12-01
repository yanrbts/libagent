/**
 * Copyright (c) 2026 yanrbts
 *
 * Unity unit tests for lib_exec sandbox command execution and tool adapter.
 */

#include "unity.h"
#include "lib_exec.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *g_orig_path = NULL;
static char  g_fake_bin_dir[256];
static char  g_fake_docker_path[320];

/**
 * Create an executable stub script named `docker` in a temporary directory and
 * prepend it to PATH so `popen("timeout ... docker exec ...")` runs deterministically.
 */
static void setup_fake_docker_script(const char *body)
{
    FILE *fp = NULL;

    snprintf(g_fake_bin_dir, sizeof(g_fake_bin_dir), "/tmp/lib_exec_test_%ld", (long)getpid());
    (void)mkdir(g_fake_bin_dir, 0700);

    snprintf(g_fake_docker_path, sizeof(g_fake_docker_path), "%s/docker", g_fake_bin_dir);
    fp = fopen(g_fake_docker_path, "w");
    TEST_ASSERT_NOT_NULL(fp);
    fputs("#!/bin/sh\n", fp);
    fputs(body, fp);
    fclose(fp);

    TEST_ASSERT_EQUAL_INT(0, chmod(g_fake_docker_path, 0755));

    const char *cur_path = getenv("PATH");
    size_t len = strlen(g_fake_bin_dir) + (cur_path ? strlen(cur_path) : 0u) + 4u;
    char *new_path = (char *)malloc(len);
    TEST_ASSERT_NOT_NULL(new_path);
    if (cur_path && cur_path[0] != '\0') {
        snprintf(new_path, len, "%s:%s", g_fake_bin_dir, cur_path);
    } else {
        snprintf(new_path, len, "%s", g_fake_bin_dir);
    }
    setenv("PATH", new_path, 1);
    free(new_path);
}

static void teardown_fake_docker_script(void)
{
    if (g_orig_path != NULL) {
        setenv("PATH", g_orig_path, 1);
        free(g_orig_path);
        g_orig_path = NULL;
    }
    if (g_fake_docker_path[0] != '\0') {
        unlink(g_fake_docker_path);
        g_fake_docker_path[0] = '\0';
    }
    if (g_fake_bin_dir[0] != '\0') {
        rmdir(g_fake_bin_dir);
        g_fake_bin_dir[0] = '\0';
    }
}

void setUp(void)
{
    const char *p = getenv("PATH");
    g_orig_path = p ? strdup(p) : NULL;
}

void tearDown(void)
{
    teardown_fake_docker_script();
}

/* ---------- Context Lifecycle & Invalid Arguments ---------- */

void test_lib_exec_new_rejects_null_or_empty_container(void)
{
    lib_exec_cfg_t cfg_null_id = { .container_id = NULL };
    lib_exec_cfg_t cfg_empty_id = { .container_id = "" };

    TEST_ASSERT_NULL(lib_exec_new(NULL));
    TEST_ASSERT_NULL(lib_exec_new(&cfg_null_id));
    TEST_ASSERT_NULL(lib_exec_new(&cfg_empty_id));
}

void test_lib_exec_run_rejects_invalid_args_and_empty_request(void)
{
    lib_exec_cfg_t cfg = { .container_id = "sandbox-ctr", .scope_mode = LIB_EXEC_SCOPE_NONE };
    lib_exec_ctx_t *ctx = lib_exec_new(&cfg);
    lib_exec_res_t res;
    lib_exec_req_t empty_req;

    TEST_ASSERT_NOT_NULL(ctx);
    memset(&res, 0, sizeof(res));
    memset(&empty_req, 0, sizeof(empty_req));

    TEST_ASSERT_EQUAL_INT(LIB_EXEC_ERR_ARG, lib_exec_run(NULL, &empty_req, &res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_ERR_ARG, lib_exec_run(ctx, NULL, &res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_ERR_ARG, lib_exec_run(ctx, &empty_req, NULL));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_ERR_ARG, lib_exec_run(ctx, &empty_req, &res));

    lib_exec_free(ctx);
}

/* ---------- Scope Policy Enforcement ---------- */

void test_scope_contains_allows_matching_target_and_blocks_out_of_scope(void)
{
    lib_exec_cfg_t cfg = {
        .container_id = "sandbox-ctr",
        .allowed_scope = "10.10.0.5, example.org",
        .scope_mode = LIB_EXEC_SCOPE_CONTAINS,
        .default_timeout_s = 5
    };
    lib_exec_ctx_t *ctx = lib_exec_new(&cfg);
    lib_exec_res_t res;

    TEST_ASSERT_NOT_NULL(ctx);
    setup_fake_docker_script(
        "shift\n" /* container_id */
        "shift\n" /* /bin/sh */
        "shift\n" /* -c */
        "shift\n" /* timeout */
        "printf 'RAN:%s\\n' \"$1\"\n"
        "exit 0\n"
    );

    /* Avoid matching 10.10.0.50 when allowed scope is 10.10.0.5 */
    lib_exec_req_t bad_req = {
        .target = "10.10.0.50",
        .cmd = "echo probe",
        .override_scope = 1
    };
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_ERR_SCOPE, lib_exec_run(ctx, &bad_req, &res));
    TEST_ASSERT_NULL(res.output);

    /* Matching target passes */
    const char *argv_ok[] = { "echo", "hello", NULL };
    lib_exec_req_t ok_req = {
        .target = "10.10.0.5",
        .argv = argv_ok,
        .override_scope = -1
    };
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_OK, lib_exec_run(ctx, &ok_req, &res));
    TEST_ASSERT_EQUAL_INT(0, res.exit_code);
    TEST_ASSERT_NOT_NULL(res.output);
    TEST_ASSERT_NOT_NULL(strstr(res.output, "10.10.0.5"));
    lib_exec_res_reset(&res);
    TEST_ASSERT_NULL(res.output);

    lib_exec_free(ctx);
}

void test_scope_prefix_and_override_scope(void)
{
    lib_exec_cfg_t cfg = {
        .container_id = "sandbox-ctr",
        .allowed_scope = "192.168.1.",
        .scope_mode = LIB_EXEC_SCOPE_PREFIX,
        .default_timeout_s = 5
    };
    lib_exec_ctx_t *ctx = lib_exec_new(&cfg);
    lib_exec_res_t res;

    TEST_ASSERT_NOT_NULL(ctx);
    setup_fake_docker_script("exit 0\n");

    lib_exec_req_t prefix_ok = {
        .target = "192.168.1.10",
        .cmd = "id"
    };
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_OK, lib_exec_run(ctx, &prefix_ok, &res));
    lib_exec_res_reset(&res);

    /* override_scope = 0 disables scope check for this call */
    lib_exec_req_t bypassed = {
        .target = "8.8.8.8",
        .cmd = "id",
        .override_scope = 0
    };
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_OK, lib_exec_run(ctx, &bypassed, &res));
    lib_exec_res_reset(&res);

    /* Runtime scope update via lib_exec_set_scope */
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_OK,
                          lib_exec_set_scope(ctx, "172.16.0.9", LIB_EXEC_SCOPE_CONTAINS));
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_ERR_SCOPE, lib_exec_run(ctx, &prefix_ok, &res));

    lib_exec_free(ctx);
}

/* ---------- Output Truncation & Timeout Handling ---------- */

void test_output_truncation_and_timeout_flag(void)
{
    lib_exec_cfg_t cfg = {
        .container_id = "sandbox-ctr",
        .scope_mode = LIB_EXEC_SCOPE_NONE,
        .default_timeout_s = 5,
        .default_max_out = 16u,
        .hard_max_out = 64u
    };
    lib_exec_ctx_t *ctx = lib_exec_new(&cfg);
    lib_exec_res_t res;

    TEST_ASSERT_NOT_NULL(ctx);
    setup_fake_docker_script("printf '0123456789ABCDEF_EXTRA_BYTES'\nexit 0\n");

    lib_exec_req_t trunc_req = { .cmd = "emit_long" };
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_OK, lib_exec_run(ctx, &trunc_req, &res));
    TEST_ASSERT_EQUAL_UINT(16u, res.output_len);
    TEST_ASSERT_EQUAL_INT(1, res.truncated);
    TEST_ASSERT_EQUAL_STRING("0123456789ABCDEF", res.output);
    lib_exec_res_reset(&res);

    /* Exit code 124 maps to timed_out == 1 */
    setup_fake_docker_script("printf 'partial'\nexit 124\n");
    lib_exec_req_t to_req = { .cmd = "slow_job" };
    memset(&res, 0, sizeof(res));
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_OK, lib_exec_run(ctx, &to_req, &res));
    TEST_ASSERT_EQUAL_INT(124, res.exit_code);
    TEST_ASSERT_EQUAL_INT(1, res.timed_out);
    lib_exec_res_reset(&res);

    lib_exec_free(ctx);
}

/* ---------- Tool JSON Callback Adapter ---------- */

void test_tool_sandbox_exec_structured_argv_and_target(void)
{
    lib_exec_cfg_t cfg = {
        .container_id = "sandbox-ctr",
        .allowed_scope = "10.0.0.8",
        .scope_mode = LIB_EXEC_SCOPE_CONTAINS,
        .default_timeout_s = 5
    };
    lib_exec_ctx_t *ctx = lib_exec_new(&cfg);
    lib_tool_res_t tres;
    lib_tool_call_t call;

    TEST_ASSERT_NOT_NULL(ctx);
    setup_fake_docker_script(
        "shift\n"
        "shift\n"
        "shift\n"
        "shift\n"
        "printf 'CMD:%s\\n' \"$1\"\n"
        "exit 0\n"
    );

    memset(&tres, 0, sizeof(tres));
    memset(&call, 0, sizeof(call));
    call.name = "sandbox_exec";
    call.args_json = "{\"target\":\"10.0.0.8\",\"argv\":[\"echo\",\"ping\"]}";

    TEST_ASSERT_EQUAL_INT(LIB_TOOL_OK, lib_exec_tool_sandbox_exec(&call, ctx, &tres));
    TEST_ASSERT_EQUAL_INT(0, tres.is_error);
    TEST_ASSERT_NOT_NULL(tres.content);
    TEST_ASSERT_NOT_NULL(strstr(tres.content, "\"exit_code\":0"));
    TEST_ASSERT_NOT_NULL(strstr(tres.content, "10.0.0.8"));
    free(tres.content);

    /* Out-of-scope target returns tool error payload with LIB_TOOL_OK */
    memset(&tres, 0, sizeof(tres));
    call.args_json = "{\"target\":\"10.0.0.99\",\"argv\":[\"echo\",\"ping\"]}";
    TEST_ASSERT_EQUAL_INT(LIB_TOOL_OK, lib_exec_tool_sandbox_exec(&call, ctx, &tres));
    TEST_ASSERT_EQUAL_INT(1, tres.is_error);
    TEST_ASSERT_NOT_NULL(tres.content);
    TEST_ASSERT_NOT_NULL(strstr(tres.content, "outside allowed scope"));
    free(tres.content);

    lib_exec_free(ctx);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_lib_exec_new_rejects_null_or_empty_container);
    RUN_TEST(test_lib_exec_run_rejects_invalid_args_and_empty_request);
    RUN_TEST(test_scope_contains_allows_matching_target_and_blocks_out_of_scope);
    RUN_TEST(test_scope_prefix_and_override_scope);
    RUN_TEST(test_output_truncation_and_timeout_flag);
    RUN_TEST(test_tool_sandbox_exec_structured_argv_and_target);
    return UNITY_END();
}