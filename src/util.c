/**
 * Copyright (c) 2026 yanrbts
 *
 * This library is free software; you can redistribute it and/or modify it
 */

#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include "util.h"

int64_t lib_mono_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

int lib_set_nonblock(int fd) {
    if (fd < 0) {
        errno = EBADF;
        return -1;
    }

    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0) {
        return -1;
    }

    if ((flags & O_NONBLOCK) != 0) {
        return 0;
    }

    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

void lib_close_fd(int *fd) {
    if (!fd || *fd < 0) {
        return;
    }

    int saved_errno = errno;
    int target = *fd;
    *fd = -1;
    while (close(target) != 0) {
        if (errno != EINTR) {
            break;
        }
    }
    errno = saved_errno;
}

static inline int is_ws(unsigned char c)
{
    return c == ' ' || c == '\t' || 
           c == '\r' || c == '\n' ||
           c == '\f' || c == '\v';
}

char *lib_trim_inplace(char *s)
{
    char *end = NULL;

    if (s == NULL) {
        return NULL;
    }

    while (is_ws((unsigned char)*s)) {
        s++;
    }
    if (*s == '\0') {
        return s;
    }

    end = s + strlen(s) - 1u;
    while (end > s && is_ws((unsigned char)*end)) {
        end--;
    }
    end[1] = '\0';

    return s;
}

/**
 * Strip a single pair of matching outer quotes ('"' or '\'') in place.
 *
 * @note Expects @p s to already be trimmed; strings with leading or trailing
 *       whitespace outside the quotes (e.g., " \"foo\" ") are left untouched.
 *       Only strips one outer quote layer and performs no escape unescaping.
 *
 * @param[in,out] s  NUL-terminated string to unquote in place.
 *
 * @return Pointer to the start of @p s, or NULL if @p s is NULL.
 */
char *lib_unquote_inplace(char *s)
{
    size_t len = 0u;

    if (s == NULL) {
        return NULL;
    }

    len = strlen(s);
    if (len >= 2u && ((s[0] == '"'  && s[len - 1u] == '"') ||
                      (s[0] == '\'' && s[len - 1u] == '\''))) {
        memmove(s, s + 1u, len - 2u);
        s[len - 2u] = '\0';
    }

    return s;
}