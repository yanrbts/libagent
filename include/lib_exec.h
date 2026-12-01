/**
 * Copyright (c) 2026 yanrbts
 *
 * Generic command execution wrapper for sandboxed CLI tools over popen.
 */

#ifndef LIBAGENT_LIB_EXEC_H
#define LIBAGENT_LIB_EXEC_H

#include "lib_export.h"
#include "lib_tool.h"

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Error codes returned by sandbox command execution operations.
 */
typedef enum lib_exec_err {
    LIB_EXEC_OK        =  0,  /* Operation completed successfully */
    LIB_EXEC_ERR_ARG   = -1,  /* Invalid or NULL argument supplied */
    LIB_EXEC_ERR_MEM   = -2,  /* Dynamic memory allocation failure */
    LIB_EXEC_ERR_IO    = -3,  /* I/O error while reading or closing pipe */
    LIB_EXEC_ERR_SPAWN = -4,  /* Failed to spawn child process via popen */
    LIB_EXEC_ERR_SCOPE = -5   /* Command rejected by target scope policy */
} lib_exec_err_t;

/**
 * Target scope enforcement modes for command validation.
 */
typedef enum lib_exec_scope_mode {
    LIB_EXEC_SCOPE_NONE     = 0,  /* Disable scope enforcement */
    LIB_EXEC_SCOPE_CONTAINS = 1,  /* Require scope token with non-identifier boundaries */
    LIB_EXEC_SCOPE_PREFIX   = 2   /* Require command to begin with scope token */
} lib_exec_scope_mode_t;

/**
 * Configuration parameters used to initialize a sandbox execution context.
 */
typedef struct lib_exec_cfg {
    const char            *container_id;      /* Target container name or ID */
    const char            *allowed_scope;     /* Authorized target/scope token (optional) */
    lib_exec_scope_mode_t  scope_mode;        /* Default scope matching policy */
    int                    default_timeout_s; /* Default command timeout in seconds (<=0 -> default) */
    size_t                 default_max_out;   /* Default captured output limit in bytes (<=0 -> default) */
    size_t                 hard_max_out;      /* Upper ceiling for output capture per call (<=0 -> default) */
} lib_exec_cfg_t;

/**
 * Opaque execution context managing sandbox target and resource limits.
 */
typedef struct lib_exec_ctx lib_exec_ctx_t;

/**
 * Per-invocation structured command execution request parameters.
 */
typedef struct lib_exec_req {
    const char        *target;           /* Primary target: IP, CIDR, hostname, or URL */
    const char *const *argv;             /* Optional NULL-terminated argument vector */
    const char        *cmd;              /* Shell command string executed inside the sandbox */
    int                timeout_s;        /* Command timeout in seconds (<=0 uses context default) */
    size_t             max_output_bytes; /* Per-call output cap in bytes (0 uses context default) */
    int                override_scope;   /* -1: use context mode; 0: skip check; >0: force check */
} lib_exec_req_t;

/**
 * Captured output and process termination metadata from a sandbox execution.
 */
typedef struct lib_exec_res {
    char  *output;     /* Heap-allocated NUL-terminated combined stdout and stderr */
    size_t output_len; /* Byte length of captured output excluding NUL terminator */
    int    exit_code;  /* Exit status code, 128+signal, or -1 on wait failure */
    int    timed_out;  /* Non-zero if terminated due to timeout (exit_code == 124) */
    int    truncated;  /* Non-zero if output exceeded the configured byte cap */
} lib_exec_res_t;

/**
 * Allocate and initialize a sandbox execution context.
 *
 * @param[in] cfg  Context configuration specifying container and execution bounds.
 * @return         Newly allocated context handle, or NULL on invalid input or OOM.
 */
LIBAGENT_API lib_exec_ctx_t *lib_exec_new(const lib_exec_cfg_t *cfg);

/**
 * Release all resources associated with a sandbox execution context.
 *
 * @param[in] ctx  Execution context handle to destroy (NULL is a safe no-op).
 */
LIBAGENT_API void lib_exec_free(lib_exec_ctx_t *ctx);

/**
 * Update the authorized target scope and enforcement mode on an existing context.
 *
 * @param[in,out] ctx           Target execution context.
 * @param[in]     allowed_scope Replacement scope token string (NULL or empty clears scope).
 * @param[in]     mode          New scope matching mode to apply.
 * @return                      LIB_EXEC_OK on success, or an error code on failure.
 */
LIBAGENT_API lib_exec_err_t lib_exec_set_scope(lib_exec_ctx_t       *ctx,
                                               const char           *allowed_scope,
                                               lib_exec_scope_mode_t mode);

/**
 * Execute a shell command inside the sandbox via popen with timeout and output bounds.
 *
 * @param[in]  ctx      Initialized sandbox execution context.
 * @param[in]  req      Request specification containing the command and optional overrides.
 * @param[out] out_res  Populated execution result structure; caller must call lib_exec_res_reset().
 * @return              LIB_EXEC_OK on completed execution, or a negative lib_exec_err_t code.
 */
LIBAGENT_API lib_exec_err_t lib_exec_run(lib_exec_ctx_t       *ctx,
                                         const lib_exec_req_t *req,
                                         lib_exec_res_t       *out_res);

/**
 * Free heap memory owned by a lib_exec_res_t and reset all fields to safe defaults.
 *
 * @param[in,out] res  Execution result structure to reset (NULL is a safe no-op).
 */
LIBAGENT_API void lib_exec_res_reset(lib_exec_res_t *res);

/**
 * Tool callback adapter executing a JSON {"cmd": "..."} call against a lib_exec_ctx_t.
 *
 * @param[in]  call      Tool invocation metadata and JSON argument string.
 * @param[in]  tool_ctx  Opaque pointer to initialized lib_exec_ctx_t (falls back to call->user_ctx).
 * @param[out] out_res   Tool result structure populated with serialized JSON output.
 * @return               LIB_TOOL_OK on completion, or a negative lib_tool_err_t code.
 */
LIBAGENT_API lib_tool_err_t lib_exec_tool_sandbox_exec(const lib_tool_call_t *call,
                                                       void                  *tool_ctx,
                                                       lib_tool_res_t        *out_res);
                                            
/**
 * Execute a command directly via execvp without a shell.
 * Streams child stdout/stderr directly to the console.
 *
 * @param[in] argv  NULL-terminated argument vector (argv[0] is command name/path).
 * @return          0 on exit status 0, or -1 on invalid input, spawn failure, or non-zero exit.
 */
LIBAGENT_API int lib_exec_argv(char *const argv[]);

#ifdef __cplusplus
}
#endif

#endif /* LIBAGENT_LIB_EXEC_H */