#define _GNU_SOURCE

#include "cli/tools/cli_tool_output.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static size_t count_lines(const char *data, size_t len) {
    size_t lines = 0;

    for (size_t i = 0; i < len; i++) {
        lines += data[i] == '\n';
    }
    return lines;
}

static size_t character_start(const char *data, size_t at) {
    while (at > 0 && ((unsigned char)data[at] & 0xc0) == 0x80) {
        at--;
    }
    return at;
}

static int save_tool_output(const char *directory, const char *text,
                            size_t len, char *path, size_t path_size) {
    int fd;
    size_t written = 0;

    if (directory == NULL ||
        snprintf(path, path_size, "%s/output-XXXXXX.txt", directory) >=
            (int)path_size) {
        return 0;
    }
    fd = mkstemps(path, 4);
    if (fd < 0) {
        return 0;
    }
    while (written < len) {
        ssize_t n = write(fd, text + written, len - written);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            close(fd);
            unlink(path);
            return 0;
        }
        written += (size_t)n;
    }
    return close(fd) == 0;
}

oi_status oi_cli_tool_output_bound(const char *text, size_t len,
                                   size_t limit, const char *directory,
                                   struct oi_cli_bytebuf *out_bounded) {
    char path[4096];
    char marker[4096 + 256];
    size_t head_end;
    size_t tail_start;
    const char *newline;
    int marker_len;
    oi_status st;

    if (limit == 0 || len <= limit) {
        return OI_OK;
    }
    head_end = character_start(text, limit / 4);
    newline = memrchr(text, '\n', head_end);
    if (newline != NULL) {
        head_end = (size_t)(newline - text) + 1;
    }
    tail_start = character_start(text, len - (limit - limit / 4));
    newline = tail_start > 0 && text[tail_start - 1] == '\n'
                  ? NULL
                  : memchr(text + tail_start, '\n', len - tail_start);
    if (newline != NULL && (size_t)(newline - text) + 1 < len) {
        tail_start = (size_t)(newline - text) + 1;
    }
    size_t first_omitted = count_lines(text, head_end) + 1;
    size_t last_omitted = count_lines(text, tail_start);
    if (last_omitted < first_omitted) {
        last_omitted = first_omitted;
    }
    int saved = save_tool_output(directory, text, len, path, sizeof path);
    if (saved) {
        marker_len = snprintf(
            marker, sizeof marker,
            "[oi: lines %zu-%zu (%zu of %zu bytes) are omitted. For this "
            "run, the full output is in %s: read it with offset %zu.]\n",
            first_omitted, last_omitted, tail_start - head_end, len, path,
            first_omitted);
    } else {
        marker_len = snprintf(
            marker, sizeof marker,
            "[oi: lines %zu-%zu (%zu of %zu bytes) are omitted. The full "
            "output was not saved.]\n",
            first_omitted, last_omitted, tail_start - head_end, len);
    }
    if (marker_len < 0 || (size_t)marker_len >= sizeof marker) {
        return OI_ERR_NOMEM;
    }
    if (tail_start - head_end <= (size_t)marker_len) {
        if (saved) {
            unlink(path);
        }
        return OI_OK;
    }
    st = oi_cli_bytebuf_append(out_bounded, text, head_end);
    if (st == OI_OK && head_end > 0 && text[head_end - 1] != '\n') {
        st = oi_cli_bytebuf_append(out_bounded, "\n", 1);
    }
    if (st == OI_OK) {
        st = oi_cli_bytebuf_append(out_bounded, marker, (size_t)marker_len);
    }
    if (st == OI_OK) {
        st = oi_cli_bytebuf_append(out_bounded, text + tail_start,
                                   len - tail_start);
    }
    if (st != OI_OK) {
        oi_cli_bytebuf_free(out_bounded);
    }
    return st;
}
