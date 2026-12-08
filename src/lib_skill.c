/**
 * Copyright (c) 2026 yanrbts
 *
 * Skill registry and prompt/tool-tag binding implementation for libagent.
 */
#include "lib_skill.h"
#include "lib_error.h"
#include "md4c.h"
#include "util.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <yaml.h>

#define LIB_SKILL_MAX_ITEMS         256u
#define LIB_SKILL_DEF_SEP           "\n\n"
#define LIB_SKILL_INIT_BUF          256u
#define LIB_SKILL_MAX_FILE_BYTES    (512u * 1024u)
#define LIB_SKILL_MAX_PATH_LEN      4096
#define LIB_SKILL_DEFAULT_DESC      "Skill loaded from SKILL.md"

typedef struct lib_skill_entry {
    char  *name;       /* Heap-allocated unique skill identifier */
    char  *desc;       /* Heap-allocated skill summary */
    char  *prompt;     /* Heap-allocated skill instruction prompt */
    size_t prompt_len; /* Cached byte length of prompt */
    char  *tool_tag;   /* Optional heap-allocated tool tag filter */
    int    enabled;    /* Non-zero if skill is currently enabled */
} lib_skill_entry_t;

struct lib_skill_reg {
    lib_skill_entry_t *items; /* Heap-allocated skill entry array */
    size_t             count; /* Active number of registered skills */
    size_t             cap;   /* Allocated capacity of items array */
};

static void lib_skill_entry_free(lib_skill_entry_t *ent)
{
    if (ent == NULL) {
        return;
    }
    free(ent->name);
    free(ent->desc);
    free(ent->prompt);
    free(ent->tool_tag);
    memset(ent, 0, sizeof(*ent));
}

static size_t lib_skill_find_idx(const lib_skill_reg_t *reg, const char *name)
{
    size_t i = 0u;

    if (reg == NULL || name == NULL) {
        return (size_t)-1;
    }
    for (i = 0u; i < reg->count; i++) {
        if (reg->items[i].name != NULL && strcmp(reg->items[i].name, name) == 0) {
            return i;
        }
    }
    return (size_t)-1;
}

static void lib_skill_fill_info(const lib_skill_entry_t *ent, lib_skill_info_t *out)
{
    out->name     = ent->name;
    out->desc     = ent->desc;
    out->prompt   = ent->prompt;
    out->tool_tag = ent->tool_tag;
    out->enabled  = ent->enabled;
}

static int lib_skill_ensure_cap(lib_skill_reg_t *reg, size_t need)
{
    lib_skill_entry_t *next_items = NULL;
    size_t             next_cap   = 0u;

    if (need <= reg->cap) {
        return 0;
    }
    if (need > LIB_SKILL_MAX_ITEMS) {
        return -1;
    }

    next_cap = (reg->cap == 0u) ? 8u : reg->cap * 2u;
    while (next_cap < need) {
        next_cap *= 2u;
    }
    if (next_cap > LIB_SKILL_MAX_ITEMS) {
        next_cap = LIB_SKILL_MAX_ITEMS;
    }

    next_items = (lib_skill_entry_t *)realloc(reg->items, next_cap * sizeof(*next_items));
    if (lib_unlikely(next_items == NULL)) {
        return -1;
    }

    memset(next_items + reg->cap, 0, (next_cap - reg->cap) * sizeof(*next_items));
    reg->items = next_items;
    reg->cap   = next_cap;
    return 0;
}

static int lib_skill_buf_append(char       **buf,
                                size_t      *cap,
                                size_t      *len,
                                const char  *data,
                                size_t       dlen)
{
    size_t need     = 0u;
    size_t next_cap = 0u;
    char  *next_buf = NULL;

    if (dlen == 0u) {
        return 0;
    }

    if (*len > SIZE_MAX - dlen - 1u) {
        return -1;
    }
    need = *len + dlen + 1u;

    if (need > *cap) {
        next_cap = (*cap == 0u) ? LIB_SKILL_INIT_BUF : *cap;
        while (next_cap < need) {
            if (next_cap > (SIZE_MAX / 2u)) {
                return -1;
            }
            next_cap *= 2u;
        }
        next_buf = (char *)realloc(*buf, next_cap);
        if (lib_unlikely(next_buf == NULL)) {
            return -1;
        }
        *buf = next_buf;
        *cap = next_cap;
    }

    memcpy(*buf + *len, data, dlen);
    *len += dlen;
    (*buf)[*len] = '\0';
    return 0;
}

const char *lib_skill_strerror(lib_skill_err_t err)
{
    switch (err) {
    case LIB_SKILL_OK:        return "ok";
    case LIB_SKILL_ERR_ARG:   return "invalid argument";
    case LIB_SKILL_ERR_MEM:   return "out of memory";
    case LIB_SKILL_ERR_EXIST: return "skill already exists";
    case LIB_SKILL_ERR_NOENT: return "skill not found";
    case LIB_SKILL_ERR_FULL:  return "skill registry full";
    default:                  return "unknown skill error";
    }
}

lib_skill_reg_t *lib_skill_new(void)
{
    lib_skill_reg_t *reg = (lib_skill_reg_t *)calloc(1u, sizeof(*reg));

    if (lib_unlikely(reg == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                         "failed to allocate skill registry");
        return NULL;
    }
    return reg;
}

void lib_skill_free(lib_skill_reg_t *reg)
{
    size_t i = 0u;

    if (lib_unlikely(reg == NULL)) {
        return;
    }
    for (i = 0u; i < reg->count; i++) {
        lib_skill_entry_free(&reg->items[i]);
    }
    free(reg->items);
    free(reg);
}

lib_skill_err_t lib_skill_add(lib_skill_reg_t        *reg,
                              const lib_skill_spec_t *spec)
{
    lib_skill_entry_t ent;
    int               oom = 0;

    if (lib_unlikely(reg == NULL || spec == NULL ||
                     spec->name == NULL || spec->name[0] == '\0')) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "skill registry and non-empty skill name are required");
        return LIB_SKILL_ERR_ARG;
    }

    if (lib_unlikely(lib_skill_find_idx(reg, spec->name) != (size_t)-1)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_STATE,
                         "skill '%s' already registered", spec->name);
        return LIB_SKILL_ERR_EXIST;
    }

    if (lib_unlikely(reg->count >= LIB_SKILL_MAX_ITEMS)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_STATE,
                         "skill registry reached capacity (%u)",
                         (unsigned)LIB_SKILL_MAX_ITEMS);
        return LIB_SKILL_ERR_FULL;
    }

    if (lib_unlikely(lib_skill_ensure_cap(reg, reg->count + 1u) != 0)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                         "failed to grow skill registry capacity");
        return LIB_SKILL_ERR_MEM;
    }

    memset(&ent, 0, sizeof(ent));
    ent.name = lib_strdup_ex(spec->name, &oom);
    if (lib_unlikely(oom || ent.name == NULL)) {
        lib_skill_entry_free(&ent);
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                         "out of memory duplicating skill name");
        return LIB_SKILL_ERR_MEM;
    }

    if (spec->desc != NULL) {
        ent.desc = lib_strdup_ex(spec->desc, &oom);
        if (lib_unlikely(oom || ent.desc == NULL)) {
            lib_skill_entry_free(&ent);
            lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                             "out of memory duplicating skill desc");
            return LIB_SKILL_ERR_MEM;
        }
    }

    if (spec->prompt != NULL) {
        ent.prompt = lib_strdup_ex(spec->prompt, &oom);
        if (lib_unlikely(oom || ent.prompt == NULL)) {
            lib_skill_entry_free(&ent);
            lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                             "out of memory duplicating skill prompt");
            return LIB_SKILL_ERR_MEM;
        }
        ent.prompt_len = strlen(ent.prompt);
    }

    if (spec->tool_tag != NULL && spec->tool_tag[0] != '\0') {
        ent.tool_tag = lib_strdup_ex(spec->tool_tag, &oom);
        if (lib_unlikely(oom || ent.tool_tag == NULL)) {
            lib_skill_entry_free(&ent);
            lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                             "out of memory duplicating skill tool_tag");
            return LIB_SKILL_ERR_MEM;
        }
    }

    ent.enabled = (spec->enabled != 0) ? 1 : 0;

    reg->items[reg->count] = ent;
    reg->count++;
    return LIB_SKILL_OK;
}

lib_skill_err_t lib_skill_remove(lib_skill_reg_t *reg,
                                 const char      *name)
{
    size_t idx  = 0u;
    size_t tail = 0u;

    if (lib_unlikely(reg == NULL || name == NULL || name[0] == '\0')) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "skill registry and non-empty skill name are required");
        return LIB_SKILL_ERR_ARG;
    }

    idx = lib_skill_find_idx(reg, name);
    if (lib_unlikely(idx == (size_t)-1)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOT_FOUND,
                         "skill '%s' not found", name);
        return LIB_SKILL_ERR_NOENT;
    }

    lib_skill_entry_free(&reg->items[idx]);
    tail = reg->count - idx - 1u;
    if (tail > 0u) {
        memmove(&reg->items[idx], &reg->items[idx + 1u], tail * sizeof(*reg->items));
    }
    reg->count--;
    memset(&reg->items[reg->count], 0, sizeof(*reg->items));
    return LIB_SKILL_OK;
}

lib_skill_err_t lib_skill_set_enabled(lib_skill_reg_t *reg,
                                      const char      *name,
                                      int              enabled)
{
    size_t idx = 0u;

    if (lib_unlikely(reg == NULL || name == NULL || name[0] == '\0')) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "skill registry and non-empty skill name are required");
        return LIB_SKILL_ERR_ARG;
    }

    idx = lib_skill_find_idx(reg, name);
    if (lib_unlikely(idx == (size_t)-1)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOT_FOUND,
                         "skill '%s' not found", name);
        return LIB_SKILL_ERR_NOENT;
    }

    reg->items[idx].enabled = (enabled != 0) ? 1 : 0;
    return LIB_SKILL_OK;
}

lib_skill_err_t lib_skill_get(const lib_skill_reg_t *reg,
                              const char            *name,
                              lib_skill_info_t      *out_info)
{
    size_t idx = 0u;

    if (lib_unlikely(reg == NULL || name == NULL || name[0] == '\0' || out_info == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "invalid arguments to lib_skill_get");
        return LIB_SKILL_ERR_ARG;
    }

    idx = lib_skill_find_idx(reg, name);
    if (lib_unlikely(idx == (size_t)-1)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOT_FOUND,
                         "skill '%s' not found", name);
        return LIB_SKILL_ERR_NOENT;
    }

    lib_skill_fill_info(&reg->items[idx], out_info);
    return LIB_SKILL_OK;
}

size_t lib_skill_count(const lib_skill_reg_t *reg)
{
    return (reg != NULL) ? reg->count : 0u;
}

lib_skill_err_t lib_skill_list(const lib_skill_reg_t  *reg,
                               int                     enabled_only,
                               lib_skill_info_t      **out_items,
                               size_t                 *out_count)
{
    lib_skill_info_t *arr   = NULL;
    size_t            cnt   = 0u;
    size_t            i     = 0u;
    size_t            match = 0u;

    if (lib_unlikely(reg == NULL || out_items == NULL || out_count == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "invalid arguments to lib_skill_list");
        return LIB_SKILL_ERR_ARG;
    }

    *out_items = NULL;
    *out_count = 0u;

    for (i = 0u; i < reg->count; i++) {
        if (!enabled_only || reg->items[i].enabled != 0) {
            cnt++;
        }
    }

    if (cnt == 0u) {
        return LIB_SKILL_OK;
    }

    arr = (lib_skill_info_t *)calloc(cnt, sizeof(*arr));
    if (lib_unlikely(arr == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                         "failed to allocate skill list");
        return LIB_SKILL_ERR_MEM;
    }

    for (i = 0u; i < reg->count; i++) {
        if (!enabled_only || reg->items[i].enabled != 0) {
            lib_skill_fill_info(&reg->items[i], &arr[match]);
            match++;
        }
    }

    *out_items = arr;
    *out_count = match;
    return LIB_SKILL_OK;
}

void lib_skill_free_list(lib_skill_info_t *items)
{
    free(items);
}

lib_skill_err_t lib_skill_build_prompt(const lib_skill_reg_t  *reg,
                                       const char             *sep,
                                       char                  **out_prompt)
{
    const char *eff_sep = NULL;
    size_t      sep_len = 0u;
    char       *buf     = NULL;
    size_t      cap     = 0u;
    size_t      len     = 0u;
    size_t      emitted = 0u;
    size_t      i       = 0u;

    if (lib_unlikely(reg == NULL || out_prompt == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "invalid arguments to lib_skill_build_prompt");
        return LIB_SKILL_ERR_ARG;
    }

    *out_prompt = NULL;
    eff_sep = (sep != NULL) ? sep : LIB_SKILL_DEF_SEP;
    sep_len = strlen(eff_sep);

    buf = (char *)malloc(LIB_SKILL_INIT_BUF);
    if (lib_unlikely(buf == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                         "failed to allocate combined skill prompt");
        return LIB_SKILL_ERR_MEM;
    }
    cap = LIB_SKILL_INIT_BUF;
    buf[0] = '\0';

    for (i = 0u; i < reg->count; i++) {
        const lib_skill_entry_t *ent = &reg->items[i];

        if (!ent->enabled || ent->prompt == NULL || ent->prompt_len == 0u) {
            continue;
        }

        if (emitted > 0u && sep_len > 0u) {
            if (lib_unlikely(lib_skill_buf_append(&buf, &cap, &len, eff_sep, sep_len) != 0)) {
                free(buf);
                lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                                 "failed to append prompt separator");
                return LIB_SKILL_ERR_MEM;
            }
        }

        if (lib_unlikely(lib_skill_buf_append(&buf, &cap, &len, ent->prompt, ent->prompt_len) != 0)) {
            free(buf);
            lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                             "failed to append skill prompt");
            return LIB_SKILL_ERR_MEM;
        }
        emitted++;
    }

    if (len + 1u < cap) {
        char *shrunk = (char *)realloc(buf, len + 1u);
        if (shrunk != NULL) {
            buf = shrunk;
        }
    }

    *out_prompt = buf;
    return LIB_SKILL_OK;
}



/**
 * Read a regular file into a NUL-terminated heap buffer.
 *
 * @param[in]  path     File path to read.
 * @param[out] out_buf  Receives allocated buffer on success; caller frees.
 *
 * @return LIB_SKILL_OK on success, LIB_SKILL_ERR_MEM on OOM, or
 *         LIB_SKILL_ERR_ARG on I/O or size error.
 */
static lib_skill_err_t skill_read_file(const char *path, char **out_buf)
{
    struct stat st;
    FILE       *fp    = NULL;
    char       *buf   = NULL;
    size_t      nread = 0u;

    *out_buf = NULL;

    /**
     * Check that the file exists, is a regular file, and is not too large.
     * max size is LIB_SKILL_MAX_FILE_BYTES (512 KiB) to avoid excessive memory usage.
     */
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return LIB_SKILL_ERR_ARG;
    }
    if (st.st_size < 0 || (size_t)st.st_size > LIB_SKILL_MAX_FILE_BYTES) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "skill file '%s' invalid or exceeds %u bytes",
                         path, (unsigned)LIB_SKILL_MAX_FILE_BYTES);
        return LIB_SKILL_ERR_ARG;
    }

    fp = fopen(path, "rb");
    if (fp == NULL) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_IO,
                         "failed to open skill file '%s' (errno=%d)", path, errno);
        return LIB_SKILL_ERR_ARG;
    }

    buf = (char *)malloc((size_t)st.st_size + 1u);
    if (lib_unlikely(buf == NULL)) {
        (void)fclose(fp);
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_NOMEM,
                         "failed to allocate buffer for '%s'", path);
        return LIB_SKILL_ERR_MEM;
    }

    nread = fread(buf, 1u, (size_t)st.st_size, fp);
    (void)fclose(fp);
    if (nread != (size_t)st.st_size) {
        free(buf);
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_IO,
                         "short read while reading '%s'", path);
        return LIB_SKILL_ERR_ARG;
    }

    buf[nread] = '\0';
    *out_buf = buf;

    return LIB_SKILL_OK;
}

/**
 * Callback context for MD4C block scan to detect non-empty Markdown content.
 */
static int skill_md_noop_block(MD_BLOCKTYPE type, void *detail, void *userdata)
{
    (void)type;
    (void)detail;
    (void)userdata;
    return 0;
}

static int skill_md_noop_span(MD_SPANTYPE type, void *detail, void *userdata)
{
    (void)type;
    (void)detail;
    (void)userdata;
    return 0;
}

static int skill_md_any_text(MD_TEXTTYPE type, const MD_CHAR *text, MD_SIZE size, void *userdata)
{
    int *has_content = (int *)userdata;

    (void)type;
    (void)text;
    if (has_content != NULL && size > 0u) {
        *has_content = 1;
    }
    return 0;
}

static int skill_md_has_content(const char *body)
{
    MD_PARSER parser;
    int       has_content = 0;
    size_t    len         = 0u;

    if (body == NULL || body[0] == '\0') {
        return 0;
    }

    len = strlen(body);
    memset(&parser, 0, sizeof(parser));
    parser.abi_version = 0;
    parser.enter_block = skill_md_noop_block;
    parser.leave_block = skill_md_noop_block;
    parser.enter_span  = skill_md_noop_span;
    parser.leave_span  = skill_md_noop_span;
    parser.text        = skill_md_any_text;

    if (md_parse(body, (MD_SIZE)len, &parser, &has_content) != 0) {
        return 0;
    }
    return has_content;
}

/**
 * Check whether half-open line range [start, end) is a YAML frontmatter fence ("---").
 */
static int skill_is_dash_fence(const char *start, const char *end)
{
    if (start == NULL || end == NULL || start >= end) {
        return 0;
    }

    while (start < end && (*start == ' ' || *start == '\t')) {
        start++;
    }
    while (end > start && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) {
        end--;
    }

    return (size_t)(end - start) == 3u && memcmp(start, "---", 3u) == 0;
}

/**
 * Locate frontmatter slice [fm_start, fm_end) and raw body pointer in @p raw.
 *
 * @return 1 if a closed frontmatter block was found, 0 otherwise.
 */
static int skill_locate_frontmatter(const char  *raw,
                                    const char **out_fm_start,
                                    size_t      *out_fm_len,
                                    const char **out_body)
{
    const char *first_nl = strchr(raw, '\n');
    const char *cur      = NULL;
    const char *fm_start = NULL;

    *out_fm_start = NULL;
    *out_fm_len   = 0u;
    *out_body     = raw;

    if (first_nl == NULL || !skill_is_dash_fence(raw, first_nl)) {
        return 0;
    }

    fm_start = first_nl + 1;
    cur      = fm_start;

    while (*cur != '\0') {
        const char *nl      = strchr(cur, '\n');
        const char *line_end = (nl != NULL) ? nl : (cur + strlen(cur));

        if (skill_is_dash_fence(cur, line_end)) {
            const char *body = (nl != NULL) ? (nl + 1) : line_end;

            while (*body == '\r' || *body == '\n') {
                body++;
            }
            *out_fm_start = fm_start;
            *out_fm_len   = (size_t)(cur - fm_start);
            *out_body     = body;
            return 1;
        }

        if (nl == NULL) {
            break;
        }
        cur = nl + 1;
    }

    return 0;
}

/**
 * Parse a YAML frontmatter byte slice using libyaml to extract name and description.
 */
static lib_skill_err_t skill_parse_yaml_fields(const char  *fm_buf,
                                               size_t       fm_len,
                                               char       **out_name,
                                               char       **out_desc)
{
    yaml_parser_t   parser;
    yaml_event_t    event;
    int             done        = 0;
    int             in_root_map = 0;
    int             expect_val  = 0;
    char           *cur_key     = NULL;
    lib_skill_err_t rc          = LIB_SKILL_OK;

    if (!yaml_parser_initialize(&parser)) {
        return LIB_SKILL_ERR_MEM;
    }
    yaml_parser_set_input_string(&parser, (const unsigned char *)fm_buf, fm_len);

    while (!done) {
        if (!yaml_parser_parse(&parser, &event)) {
            rc = LIB_SKILL_ERR_ARG;
            break;
        }

        switch (event.type) {
        case YAML_STREAM_END_EVENT:
            done = 1;
            break;

        case YAML_MAPPING_START_EVENT:
            if (!in_root_map) {
                in_root_map = 1;
                expect_val  = 0;
            }
            break;

        case YAML_MAPPING_END_EVENT:
            if (in_root_map && cur_key == NULL) {
                in_root_map = 0;
            }
            break;

        case YAML_SCALAR_EVENT:
            if (in_root_map) {
                const char *val = (const char *)event.data.scalar.value;
                if (!expect_val) {
                    free(cur_key);
                    cur_key = strdup(val ? val : "");
                    expect_val = (cur_key != NULL) ? 1 : 0;
                    if (cur_key == NULL) {
                        rc   = LIB_SKILL_ERR_MEM;
                        done = 1;
                    }
                } else {
                    if (strcmp(cur_key, "name") == 0 && out_name != NULL && *out_name == NULL) {
                        *out_name = strdup(val ? val : "");
                        if (*out_name == NULL) {
                            rc   = LIB_SKILL_ERR_MEM;
                            done = 1;
                        }
                    } else if (strcmp(cur_key, "description") == 0 &&
                               out_desc != NULL && *out_desc == NULL) {
                        *out_desc = strdup(val ? val : "");
                        if (*out_desc == NULL) {
                            rc   = LIB_SKILL_ERR_MEM;
                            done = 1;
                        }
                    }
                    free(cur_key);
                    cur_key    = NULL;
                    expect_val = 0;
                }
            }
            break;

        default:
            break;
        }

        yaml_event_delete(&event);
    }

    free(cur_key);
    yaml_parser_delete(&parser);

    if (rc != LIB_SKILL_OK) {
        if (out_name != NULL) {
            free(*out_name);
            *out_name = NULL;
        }
        if (out_desc != NULL) {
            free(*out_desc);
            *out_desc = NULL;
        }
    }
    return rc;
}

/**
 * Parse optional YAML frontmatter via libyaml and validate/locate Markdown body via MD4C.
 *
 * @param[in]  raw          NUL-terminated skill file buffer (may be NULL).
 * @param[out] out_fm_name  Extracted frontmatter `name` (caller frees; NULL if absent).
 * @param[out] out_fm_desc  Extracted frontmatter `description` (caller frees; NULL if absent).
 * @param[out] out_body     Pointer to start of Markdown body inside @p raw.
 *
 * @return LIB_SKILL_OK on success, or a negative lib_skill_err_t code on error.
 */
static lib_skill_err_t skill_parse_frontmatter(char        *raw,
                                               char       **out_fm_name,
                                               char       **out_fm_desc,
                                               const char **out_body)
{
    const char     *fm_start = NULL;
    size_t          fm_len   = 0u;
    const char     *cand     = NULL;
    const char     *body     = raw;
    lib_skill_err_t rc       = LIB_SKILL_OK;

    if (out_fm_name != NULL) *out_fm_name = NULL;
    if (out_fm_desc != NULL) *out_fm_desc = NULL;
    if (raw == NULL) {
        if (out_body != NULL) {
            *out_body = NULL;
        }
        return LIB_SKILL_OK;
    }

    /**
     * Locate YAML frontmatter block if present, 
     * and parse it to extract `name` and `description` fields.
     */
    if (skill_locate_frontmatter(raw, &fm_start, &fm_len, &cand)) {
        /**
         * Parse YAML frontmatter fields using libyaml
         */
        rc = skill_parse_yaml_fields(fm_start, fm_len, out_fm_name, out_fm_desc);
        if (lib_unlikely(rc != LIB_SKILL_OK)) {
            lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                             "failed parsing YAML frontmatter (rc=%d)", (int)rc);
            return rc;
        }

        /**
         * Check if the Markdown body has any content.
         */
        if (skill_md_has_content(cand)) {
            body = cand;
        }
    }

    if (out_body != NULL) {
        *out_body = body;
    }

    return LIB_SKILL_OK;
}

/**
 * Determine whether a skill should be enabled based on cfg->active.
 *
 * @param[in] cfg   Skill configuration (may be NULL).
 * @param[in] name  Skill name.
 *
 * @return 1 if enabled, 0 if disabled.
 */
static int skill_resolve_enabled(const lib_skill_cfg_t *cfg, const char *name)
{
    size_t i = 0u;

    if (cfg == NULL || cfg->active == NULL || cfg->active_cnt == 0u) {
        return 1;
    }
    if (name == NULL) {
        return 0;
    }
    for (i = 0u; i < cfg->active_cnt; i++) {
        if (cfg->active[i] != NULL && strcmp(cfg->active[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Load <cfg->dir>/<entry>/SKILL.md and register it in reg via lib_skill_add().
 *
 * @param[in,out] reg        Target skill registry.
 * @param[in]     cfg        Skill configuration.
 * @param[in]     entry      Subdirectory name under cfg->dir.
 * @param[out]    out_added  Set to 1 if added or updated, 0 if skipped.
 *
 * @return LIB_SKILL_OK on success or skip, or a negative lib_skill_err_t code.
 */
static lib_skill_err_t skill_load_entry(lib_skill_reg_t       *reg,
                                        const lib_skill_cfg_t *cfg,
                                        const char            *entry,
                                        int                   *out_added)
{
    char             md_path[LIB_SKILL_MAX_PATH_LEN];
    char            *raw     = NULL;
    char            *fm_name = NULL;
    char            *fm_desc = NULL;
    const char      *body    = NULL;
    int              n       = 0;
    int              enabled = 0;
    lib_skill_err_t  rc      = LIB_SKILL_OK;
    lib_skill_spec_t spec;

    *out_added = 0;

    if (entry == NULL || entry[0] == '\0') {
        return LIB_SKILL_OK;
    }
    if (entry[0] == '.' &&
        (entry[1] == '\0' || (entry[1] == '.' && entry[2] == '\0'))) {
        return LIB_SKILL_OK;
    }

    n = snprintf(md_path, sizeof(md_path), "%s/%s/SKILL.md", cfg->dir, entry);
    if (n < 0 || (size_t)n >= sizeof(md_path)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "skill path too long for '%s/%s'", cfg->dir, entry);
        return LIB_SKILL_ERR_ARG;
    }

    rc = skill_read_file(md_path, &raw);
    /* Skip directories or entries without a valid SKILL.md file */
    if (rc == LIB_SKILL_ERR_ARG) return LIB_SKILL_OK;
    if (rc != LIB_SKILL_OK)      return rc;

    rc = skill_parse_frontmatter(raw, &fm_name, &fm_desc, &body);
    if (lib_unlikely(rc != LIB_SKILL_OK)) {
        free(raw);
        return rc;
    }

    /**
     * Determine the skill enable skill loading
     */
    enabled = skill_resolve_enabled(cfg, entry);

    memset(&spec, 0, sizeof(spec));
    spec.name     = entry;
    spec.desc     = (fm_desc != NULL && fm_desc[0] != '\0') ? fm_desc : LIB_SKILL_DEFAULT_DESC;
    spec.prompt   = (*body != '\0') ? body : raw;
    spec.tool_tag = "pentest";
    spec.enabled  = enabled;

    rc = lib_skill_add(reg, &spec);
    if (rc == LIB_SKILL_ERR_EXIST) {
        rc = lib_skill_set_enabled(reg, entry, enabled);
    }

    free(fm_name);
    free(fm_desc);
    free(raw);

    if (lib_unlikely(rc != LIB_SKILL_OK)) {
        return rc;
    }

    *out_added = 1;
    return LIB_SKILL_OK;
}

lib_skill_err_t lib_skill_load_dir(lib_skill_reg_t        *reg,
                                    const lib_skill_cfg_t *cfg,
                                    size_t                *out_cnt)
{
    DIR           *dir    = NULL;
    struct dirent *ent    = NULL;
    size_t         loaded = 0u;
    lib_skill_err_t rc    = LIB_SKILL_OK;

    if (out_cnt != NULL) *out_cnt = 0u;
    
    if (lib_unlikely(reg == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_INVALID_ARG,
                         "lib_skill_load_dir received NULL registry");
        return LIB_SKILL_ERR_ARG;
    }
    if (cfg == NULL || !cfg->enabled || cfg->dir == NULL || cfg->dir[0] == '\0') {
        return LIB_SKILL_OK;
    }

    dir = opendir(cfg->dir);
    if (lib_unlikely(dir == NULL)) {
        lib_err_emit_msg(LIB_ERR_DOM_SKILL, LIB_ERR_IO,
                         "failed to open skills directory '%s' (errno=%d)",
                         cfg->dir, errno);
        return LIB_SKILL_ERR_ARG;
    }

    while ((ent = readdir(dir)) != NULL) {
        int added = 0;

        rc = skill_load_entry(reg, cfg, ent->d_name, &added);
        if (lib_unlikely(rc != LIB_SKILL_OK)) {
            (void)closedir(dir);
            return rc;
        }
        if (added) {
            loaded++;
        }
    }

    (void)closedir(dir);
    if (out_cnt != NULL) {
        *out_cnt = loaded;
    }
    return LIB_SKILL_OK;
}