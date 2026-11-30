/**
 * Copyright (c) 2026 yanrbts
 *
 * Unity unit tests for lib_cfg JSON configuration loader.
 */

#include "unity.h"
#include "lib_cfg.h"
#include "lib_error.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <unistd.h>
#endif

static lib_cfg_t g_cfg;

void setUp(void)
{
    memset(&g_cfg, 0, sizeof(g_cfg));
}

void tearDown(void)
{
    lib_cfg_free(&g_cfg);
}

static void quiet_err_sink(const lib_err_t *err, void *userdata)
{
    (void)err;
    (void)userdata;
}

static char *write_temp_json(const char *content)
{
    char *tmpl = NULL;
    int   fd   = -1;
    FILE *fp   = NULL;

    /* Use a temporary file path for file-loading tests */
#if defined(_WIN32)
    static char win_path[260];
    if (tmpnam_s(win_path, sizeof(win_path)) != 0) {
        return NULL;
    }
    fp = fopen(win_path, "wb");
    if (fp == NULL) {
        return NULL;
    }
    (void)fwrite(content, 1u, strlen(content), fp);
    (void)fclose(fp);
    return win_path;
#else
    tmpl = (char *)malloc(32u);
    if (tmpl == NULL) {
        return NULL;
    }
    (void)snprintf(tmpl, 32u, "/tmp/lib_cfg_test_XXXXXX");
    fd = mkstemp(tmpl);
    if (fd < 0) {
        free(tmpl);
        return NULL;
    }
    fp = fdopen(fd, "wb");
    if (fp == NULL) {
        (void)close(fd);
        (void)unlink(tmpl);
        free(tmpl);
        return NULL;
    }
    (void)fwrite(content, 1u, strlen(content), fp);
    (void)fclose(fp);
    return tmpl;
#endif
}

static void remove_temp_file(const char *path)
{
    if (path != NULL && path[0] != '\0') {
        (void)remove(path);
    }
}

void test_init_defaults_populates_all_sections(void)
{
    lib_cfg_err_t rc = lib_cfg_init_defaults(&g_cfg);

    TEST_ASSERT_EQUAL_INT(LIB_CFG_OK, rc);

    TEST_ASSERT_EQUAL_INT(180000, g_cfg.http.timeout_ms);
    TEST_ASSERT_EQUAL_UINT64(1048576u, (unsigned long long)g_cfg.http.max_resp_sz);
    TEST_ASSERT_EQUAL_UINT64(64u, (unsigned long long)g_cfg.http.max_hdr_cnt);
    TEST_ASSERT_EQUAL_INT(50, g_cfg.http.poll_step_ms);
    TEST_ASSERT_NULL(g_cfg.http.ca_path);
    TEST_ASSERT_EQUAL_INT(0, g_cfg.http.tls_skip_verify);

    TEST_ASSERT_NOT_NULL(g_cfg.llm.endpoint);
    TEST_ASSERT_NOT_NULL(g_cfg.llm.model);
    TEST_ASSERT_NULL(g_cfg.llm.api_key);
    TEST_ASSERT_EQUAL_INT(180000, g_cfg.llm.timeout_ms);
    TEST_ASSERT_EQUAL_UINT64(1048576u, (unsigned long long)g_cfg.llm.max_resp_sz);
    TEST_ASSERT_FLOAT_WITHIN(0.001, 0.1, g_cfg.llm.temperature);
    TEST_ASSERT_EQUAL_INT(0, g_cfg.llm.max_tokens);

    TEST_ASSERT_NOT_NULL(g_cfg.exec.container_id);
    TEST_ASSERT_NOT_NULL(g_cfg.exec.allowed_scope);
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_SCOPE_CONTAINS, g_cfg.exec.scope_mode);
    TEST_ASSERT_EQUAL_INT(90, g_cfg.exec.default_timeout_s);
    TEST_ASSERT_EQUAL_UINT64(16384u, (unsigned long long)g_cfg.exec.default_max_out);
    TEST_ASSERT_EQUAL_UINT64(262144u, (unsigned long long)g_cfg.exec.hard_max_out);

    TEST_ASSERT_NOT_NULL(g_cfg.agent.name);
    TEST_ASSERT_NOT_NULL(g_cfg.agent.role_tag);
    TEST_ASSERT_EQUAL_UINT64(12u, (unsigned long long)g_cfg.agent.max_steps);
    TEST_ASSERT_EQUAL_INT(0, g_cfg.agent.stop_on_tool_err);
    TEST_ASSERT_NULL(g_cfg.next_agent);

    TEST_ASSERT_NOT_NULL(g_cfg.loop.name);
    TEST_ASSERT_EQUAL_UINT64(24u, (unsigned long long)g_cfg.loop.max_total_steps);
    TEST_ASSERT_EQUAL_UINT64(64u, (unsigned long long)g_cfg.loop.max_inbox_msgs);
    TEST_ASSERT_EQUAL_INT(0, g_cfg.loop.stop_on_err);

    TEST_ASSERT_NULL(g_cfg.tool_overrides);
    TEST_ASSERT_EQUAL_UINT64(0u, (unsigned long long)g_cfg.tool_override_cnt);
}

void test_load_json_full_valid_config(void)
{
    const char *json =
        "{"
        "  \"http\": {"
        "    \"timeout_ms\": 50000,"
        "    \"max_resp_sz\": 2097152,"
        "    \"max_hdr_cnt\": 128,"
        "    \"poll_step_ms\": 25,"
        "    \"ca_path\": \"/etc/ssl/certs/custom.pem\","
        "    \"tls_skip_verify\": true"
        "  },"
        "  \"llm\": {"
        "    \"endpoint\": \"http://127.0.0.1:11434/v1/chat/completions\","
        "    \"api_key\": \"secret-key\","
        "    \"model\": \"qwen2.5:14b\","
        "    \"timeout_ms\": 45000,"
        "    \"max_resp_sz\": 524288,"
        "    \"temperature\": 0.4,"
        "    \"max_tokens\": 2048"
        "  },"
        "  \"exec\": {"
        "    \"container_id\": \"cagent-box\","
        "    \"allowed_scope\": \"10.10.10.5\","
        "    \"scope_mode\": \"prefix\","
        "    \"default_timeout_s\": 120,"
        "    \"default_max_out\": 8192,"
        "    \"hard_max_out\": 65536"
        "  },"
        "  \"agent\": {"
        "    \"name\": \"scanner_agent\","
        "    \"role_tag\": \"vuln_scan\","
        "    \"max_steps\": 16,"
        "    \"stop_on_tool_err\": true,"
        "    \"next_agent\": \"reporter_agent\""
        "  },"
        "  \"loop\": {"
        "    \"name\": \"recon_loop\","
        "    \"max_total_steps\": 40,"
        "    \"max_inbox_msgs\": 128,"
        "    \"stop_on_err\": true"
        "  },"
        "  \"tools\": ["
        "    {"
        "      \"name\": \"sandbox_exec\","
        "      \"desc\": \"Run scoped command\","
        "      \"tag\": \"exec\","
        "      \"enabled\": false,"
        "      \"timeout_s\": 60,"
        "      \"max_out_b\": 4096"
        "    }"
        "  ]"
        "}";

    const lib_cfg_tool_override_t *ov = NULL;
    lib_cfg_err_t rc = lib_cfg_load_json(json, &g_cfg);

    TEST_ASSERT_EQUAL_INT(LIB_CFG_OK, rc);

    TEST_ASSERT_EQUAL_INT(50000, g_cfg.http.timeout_ms);
    TEST_ASSERT_EQUAL_UINT64(2097152u, (unsigned long long)g_cfg.http.max_resp_sz);
    TEST_ASSERT_EQUAL_UINT64(128u, (unsigned long long)g_cfg.http.max_hdr_cnt);
    TEST_ASSERT_EQUAL_INT(25, g_cfg.http.poll_step_ms);
    TEST_ASSERT_EQUAL_STRING("/etc/ssl/certs/custom.pem", g_cfg.http.ca_path);
    TEST_ASSERT_EQUAL_INT(1, g_cfg.http.tls_skip_verify);

    TEST_ASSERT_EQUAL_STRING("http://127.0.0.1:11434/v1/chat/completions", g_cfg.llm.endpoint);
    TEST_ASSERT_EQUAL_STRING("secret-key", g_cfg.llm.api_key);
    TEST_ASSERT_EQUAL_STRING("qwen2.5:14b", g_cfg.llm.model);
    TEST_ASSERT_EQUAL_INT(45000, g_cfg.llm.timeout_ms);
    TEST_ASSERT_EQUAL_UINT64(524288u, (unsigned long long)g_cfg.llm.max_resp_sz);
    TEST_ASSERT_FLOAT_WITHIN(0.001, 0.4, g_cfg.llm.temperature);
    TEST_ASSERT_EQUAL_INT(2048, g_cfg.llm.max_tokens);

    TEST_ASSERT_EQUAL_STRING("cagent-box", g_cfg.exec.container_id);
    TEST_ASSERT_EQUAL_STRING("10.10.10.5", g_cfg.exec.allowed_scope);
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_SCOPE_PREFIX, g_cfg.exec.scope_mode);
    TEST_ASSERT_EQUAL_INT(120, g_cfg.exec.default_timeout_s);
    TEST_ASSERT_EQUAL_UINT64(8192u, (unsigned long long)g_cfg.exec.default_max_out);
    TEST_ASSERT_EQUAL_UINT64(65536u, (unsigned long long)g_cfg.exec.hard_max_out);

    TEST_ASSERT_EQUAL_STRING("scanner_agent", g_cfg.agent.name);
    TEST_ASSERT_EQUAL_STRING("vuln_scan", g_cfg.agent.role_tag);
    TEST_ASSERT_EQUAL_UINT64(16u, (unsigned long long)g_cfg.agent.max_steps);
    TEST_ASSERT_EQUAL_INT(1, g_cfg.agent.stop_on_tool_err);
    TEST_ASSERT_EQUAL_STRING("reporter_agent", g_cfg.next_agent);

    TEST_ASSERT_EQUAL_STRING("recon_loop", g_cfg.loop.name);
    TEST_ASSERT_EQUAL_UINT64(40u, (unsigned long long)g_cfg.loop.max_total_steps);
    TEST_ASSERT_EQUAL_UINT64(128u, (unsigned long long)g_cfg.loop.max_inbox_msgs);
    TEST_ASSERT_EQUAL_INT(1, g_cfg.loop.stop_on_err);

    TEST_ASSERT_EQUAL_UINT64(1u, (unsigned long long)g_cfg.tool_override_cnt);
    ov = lib_cfg_find_tool_override(&g_cfg, "sandbox_exec");
    TEST_ASSERT_NOT_NULL(ov);
    TEST_ASSERT_EQUAL_STRING("Run scoped command", ov->desc);
    TEST_ASSERT_EQUAL_STRING("exec", ov->tag);
    TEST_ASSERT_EQUAL_INT(1, ov->has_enabled);
    TEST_ASSERT_EQUAL_INT(0, ov->enabled);
    TEST_ASSERT_EQUAL_INT(60, ov->timeout_s);
    TEST_ASSERT_EQUAL_UINT64(4096u, (unsigned long long)ov->max_out_b);
    TEST_ASSERT_NULL(lib_cfg_find_tool_override(&g_cfg, "non_existent_tool"));
}

void test_load_json_scope_mode_none_and_empty_clears_optional_str(void)
{
    const char *json =
        "{"
        "  \"http\": { \"ca_path\": \"\" },"
        "  \"llm\": { \"api_key\": \"\", \"temperature\": -1.0, \"max_tokens\": 0 },"
        "  \"exec\": { \"allowed_scope\": \"\", \"scope_mode\": \"none\" },"
        "  \"agent\": { \"next_agent\": \"\" }"
        "}";

    lib_cfg_err_t rc = lib_cfg_load_json(json, &g_cfg);

    TEST_ASSERT_EQUAL_INT(LIB_CFG_OK, rc);
    TEST_ASSERT_NULL(g_cfg.http.ca_path);
    TEST_ASSERT_NULL(g_cfg.llm.api_key);
    TEST_ASSERT_FLOAT_WITHIN(0.001, -1.0, g_cfg.llm.temperature);
    TEST_ASSERT_EQUAL_INT(0, g_cfg.llm.max_tokens);
    TEST_ASSERT_NULL(g_cfg.exec.allowed_scope);
    TEST_ASSERT_EQUAL_INT(LIB_EXEC_SCOPE_NONE, g_cfg.exec.scope_mode);
    TEST_ASSERT_NULL(g_cfg.next_agent);
}

void test_load_json_invalid_inputs_and_schema_errors(void)
{
    lib_cfg_err_t rc = LIB_CFG_OK;

    rc = lib_cfg_load_json(NULL, &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_ARG, rc);

    rc = lib_cfg_load_json("{}", NULL);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_ARG, rc);

    rc = lib_cfg_load_json("{ invalid json", &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_PARSE, rc);

    rc = lib_cfg_load_json("[]", &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_SCHEMA, rc);

    rc = lib_cfg_load_json("{\"exec\":{\"scope_mode\":\"bad_mode\"}}", &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_SCHEMA, rc);

    rc = lib_cfg_load_json("{\"llm\":{\"temperature\":5.0}}", &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_SCHEMA, rc);

    rc = lib_cfg_load_json("{\"tools\":[{\"name\":\"t1\",\"enabled\":1}]}", &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_SCHEMA, rc);

    rc = lib_cfg_load_json("{\"tools\":[{\"enabled\":true}]}", &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_SCHEMA, rc);
}

void test_load_file_success_and_missing(void)
{
    const char *json = "{\"agent\":{\"name\":\"file_agent\",\"max_steps\":6}}";
    char       *path = write_temp_json(json);
    lib_cfg_err_t rc = LIB_CFG_OK;

    TEST_ASSERT_NOT_NULL(path);
    rc = lib_cfg_load_file(path, &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_OK, rc);
    TEST_ASSERT_EQUAL_STRING("file_agent", g_cfg.agent.name);
    TEST_ASSERT_EQUAL_UINT64(6u, (unsigned long long)g_cfg.agent.max_steps);

    remove_temp_file(path);
#if !defined(_WIN32)
    free(path);
#endif

    rc = lib_cfg_load_file("/tmp/definitely_missing_cfg_123456.json", &g_cfg);
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_IO, rc);
}

void test_null_safety(void)
{
    TEST_ASSERT_EQUAL_INT(LIB_CFG_ERR_ARG, lib_cfg_init_defaults(NULL));
    lib_cfg_free(NULL);
    TEST_ASSERT_NULL(lib_cfg_find_tool_override(NULL, "sandbox_exec"));
    TEST_ASSERT_NULL(lib_cfg_find_tool_override(&g_cfg, NULL));
}

int main(void)
{
    lib_err_set_log_sink(quiet_err_sink, NULL);

    UNITY_BEGIN();
    RUN_TEST(test_init_defaults_populates_all_sections);
    RUN_TEST(test_load_json_full_valid_config);
    RUN_TEST(test_load_json_scope_mode_none_and_empty_clears_optional_str);
    RUN_TEST(test_load_json_invalid_inputs_and_schema_errors);
    RUN_TEST(test_load_file_success_and_missing);
    RUN_TEST(test_null_safety);
    return UNITY_END();
}