/**
 * Copyright (c) 2026 yanrbts
 *
 * JSON configuration loader populating module-native configuration structures:
 *   - lib_http_cfg_t
 *   - lib_llm_cfg_t
 *   - lib_exec_cfg_t
 *   - lib_agent_cfg_t
 *   - lib_loop_cfg_t
 *
 * Expected JSON configuration format:
 * {
 *   "http": {
 *     "timeout_ms": 180000,
 *     "max_resp_sz": 1048576,
 *     "max_hdr_cnt": 64,
 *     "poll_step_ms": 50,
 *     "ca_path": "",
 *     "tls_skip_verify": false
 *   },
 *   "llm": {
 *     "endpoint": "http://192.168.110.16:11434/v1/chat/completions",
 *     "api_key": "",
 *     "model": "gemma4:e4b",
 *     "timeout_ms": 180000,
 *     "max_resp_sz": 1048576,
 *     "temperature": 0.1,
 *     "max_tokens": 0
 *   },
 *   "exec": {
 *     "container_id": "strix-pentest-sandbox",
 *     "allowed_scope": "192.168.56.10",
 *     "scope_mode": "contains",
 *     "default_timeout_s": 90,
 *     "default_max_out": 16384,
 *     "hard_max_out": 262144
 *   },
 *   "agent": {
 *     "name": "pentest_worker",
 *     "role_tag": "pentest_recon",
 *     "max_steps": 12,
 *     "stop_on_tool_err": false,
 *     "next_agent": ""
 *   },
 *   "loop": {
 *     "name": "pentest_loop",
 *     "max_total_steps": 24,
 *     "max_inbox_msgs": 64,
 *     "stop_on_err": false
 *   },
 *   "tools": [
 *     {
 *       "name": "sandbox_exec",
 *       "desc": "Execute an authorized command inside the isolated Docker sandbox",
 *       "tag": "pentest",
 *       "enabled": true,
 *       "timeout_s": 90,
 *       "max_out_b": 16384
 *     }
 *   ]
 * }
 */

#ifndef __LIB_CFG_H__
#define __LIB_CFG_H__

#include "lib_agent.h"
#include "lib_exec.h"
#include "lib_export.h"
#include "lib_http.h"
#include "lib_llm.h"
#include "lib_loop.h"
#include "lib_skill.h"
#include "lib_tool.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Error codes returned by lib_cfg APIs.
 */
typedef enum lib_cfg_err {
    LIB_CFG_OK     =  0,  /* Configuration initialized/loaded successfully */
    LIB_CFG_ERR_ARG    = -1,  /* Invalid or NULL argument */
    LIB_CFG_ERR_IO     = -2,  /* File stat/open/read failure */
    LIB_CFG_ERR_MEM    = -3,  /* Memory allocation failure */
    LIB_CFG_ERR_PARSE  = -4,  /* Invalid JSON syntax or non-object root */
    LIB_CFG_ERR_SCHEMA = -5   /* Invalid field type, missing required value, or bad range */
} lib_cfg_err_t;

/**
 * Per-tool configuration override parsed from the "tools" array.
 */
typedef struct lib_cfg_tool_override {
    char  *name;        /* Target tool name in registry (required) */
    char  *desc;        /* Optional tool description override */
    char  *tag;         /* Optional tag override */
    int    enabled;     /* Enabled state (default: 1) */
    int    has_enabled; /* Non-zero if "enabled" was explicitly specified */
    int    timeout_s;   /* Optional per-tool timeout override in seconds (0 = unset) */
    size_t max_out_b;   /* Optional per-tool output cap in bytes (0 = unset) */
} lib_cfg_tool_override_t;

/**
 * Top-level configuration structure directly embedding module config structs.
 */
typedef struct lib_cfg {
    lib_http_cfg_t           http;
    lib_llm_cfg_t            llm;
    lib_exec_cfg_t           exec;
    lib_agent_cfg_t          agent;
    lib_loop_cfg_t           loop;
    lib_skill_cfg_t          skill;

    char                    *next_agent;          /* Optional handoff target agent name */
    lib_cfg_tool_override_t *tool_overrides;      /* Heap array of per-tool overrides */
    size_t                   tool_override_cnt;   /* Number of entries in tool_overrides */
} lib_cfg_t;

/**
 * Initialize a lib_cfg_t with safe default values.
 *
 * @param[out] cfg  Target configuration struct (must not be NULL).
 * @return          LIB_CFG_OK on success, or LIB_CFG_ERR_ARG / LIB_CFG_ERR_MEM.
 */
LIBAGENT_API lib_cfg_err_t lib_cfg_init_defaults(lib_cfg_t *cfg);

/**
 * Load and validate configuration from a JSON file path.
 *
 * @param[in]  path     Filesystem path to JSON configuration file.
 * @param[out] out_cfg  Populated configuration struct; caller must call lib_cfg_free().
 * @return              LIB_CFG_OK on success, or a negative lib_cfg_err_t code.
 */
LIBAGENT_API lib_cfg_err_t lib_cfg_load_file(const char *path, lib_cfg_t *out_cfg);

/**
 * Parse and validate configuration from a NUL-terminated JSON string.
 *
 * @param[in]  json_str  JSON configuration string.
 * @param[out] out_cfg   Populated configuration struct; caller must call lib_cfg_free().
 * @return               LIB_CFG_OK on success, or a negative lib_cfg_err_t code.
 */
LIBAGENT_API lib_cfg_err_t lib_cfg_load_json(const char *json_str, lib_cfg_t *out_cfg);

/**
 * Release all heap memory owned by cfg and reset it to zero.
 *
 * @param[in,out] cfg  Configuration struct to free (NULL-safe).
 */
LIBAGENT_API void lib_cfg_free(lib_cfg_t *cfg);

/**
 * Look up a per-tool configuration override by tool name.
 *
 * @param[in] cfg   Initialized configuration struct.
 * @param[in] name  Tool name to search for.
 * @return          Pointer to matching override entry, or NULL if not found.
 */
LIBAGENT_API const lib_cfg_tool_override_t *lib_cfg_find_tool_override(
    const lib_cfg_t *cfg,
    const char      *name);

#ifdef __cplusplus
}
#endif

#endif /* LIBAGENT_LIB_CFG_H */