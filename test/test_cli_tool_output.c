#define _GNU_SOURCE

#include "cli/tools/cli_tool_output.h"
#include "test.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *numbered_lines(size_t count, size_t *out_len) {
    size_t cap = count * 16 + 1;
    char *text = malloc(cap);
    size_t len = 0;

    if (text == NULL) {
        return NULL;
    }
    for (size_t i = 1; i <= count; i++) {
        len += (size_t)snprintf(text + len, cap - len, "line-%zu\n", i);
    }
    *out_len = len;
    return text;
}

static int ends_with(const struct oi_cli_bytebuf *buf, const char *suffix) {
    size_t suffix_len = strlen(suffix);

    return buf->len >= suffix_len &&
           memcmp(buf->data + buf->len - suffix_len, suffix, suffix_len) == 0;
}

static const char *find(const struct oi_cli_bytebuf *buf, const char *needle) {
    return memmem(buf->data, buf->len, needle, strlen(needle));
}

TEST(output_within_the_limit_is_not_changed) {
    struct oi_cli_bytebuf out;
    size_t len = 0;
    char *text = numbered_lines(10, &len);

    oi_cli_bytebuf_init(&out);
    CHECK(text != NULL);
    CHECK_EQ(oi_cli_tool_output_bound(text, len, len, NULL, &out), OI_OK);
    CHECK(out.data == NULL);
    CHECK_EQ(oi_cli_tool_output_bound(text, len, 0, NULL, &out), OI_OK);
    CHECK(out.data == NULL);
    free(text);
}

TEST(long_output_keeps_whole_lines_around_the_marker) {
    struct oi_cli_bytebuf out;
    size_t len = 0;
    char *text = numbered_lines(2000, &len);
    const char *marker;

    oi_cli_bytebuf_init(&out);
    CHECK(text != NULL);
    CHECK_EQ(oi_cli_tool_output_bound(text, len, 4096, NULL, &out), OI_OK);
    CHECK(out.data != NULL);
    CHECK(out.len < 4096 + 256);
    CHECK(out.len >= 7 && memcmp(out.data, "line-1\n", 7) == 0);
    CHECK(ends_with(&out, "\nline-2000\n"));
    marker = find(&out, "[oi: lines ");
    CHECK(marker != NULL);
    CHECK(marker != NULL && marker > out.data && marker[-1] == '\n');
    CHECK(find(&out, "The full output was not saved.]\n") != NULL);
    oi_cli_bytebuf_free(&out);
    free(text);
}

TEST(saved_output_holds_the_full_text) {
    struct oi_cli_bytebuf out;
    char directory[64];
    char saved[4096];
    size_t len = 0;
    char *text = numbered_lines(2000, &len);
    const char *path;
    const char *end;
    FILE *file;
    char *copy;

    snprintf(directory, sizeof directory, "/tmp/oi-tool-output-%ld-XXXXXX",
             (long)getpid());
    CHECK(mkdtemp(directory) != NULL);
    oi_cli_bytebuf_init(&out);
    CHECK(text != NULL);
    CHECK_EQ(oi_cli_tool_output_bound(text, len, 4096, directory, &out),
             OI_OK);
    path = find(&out, directory);
    CHECK(path != NULL);
    end = path == NULL
              ? NULL
              : memchr(path, ':', out.len - (size_t)(path - out.data));
    CHECK(end != NULL);
    if (path != NULL && end != NULL && (size_t)(end - path) < sizeof saved) {
        memcpy(saved, path, (size_t)(end - path));
        saved[end - path] = '\0';
        copy = malloc(len + 1);
        file = fopen(saved, "r");
        CHECK(file != NULL && copy != NULL);
        if (file != NULL && copy != NULL) {
            CHECK_EQ(fread(copy, 1, len + 1, file), len);
            CHECK(memcmp(copy, text, len) == 0);
        }
        if (file != NULL) {
            fclose(file);
        }
        free(copy);
        unlink(saved);
    }
    rmdir(directory);
    oi_cli_bytebuf_free(&out);
    free(text);
}

TEST(output_is_not_cut_when_the_marker_saves_nothing) {
    struct oi_cli_bytebuf out;
    size_t len = 0;
    char *text = numbered_lines(200, &len);

    oi_cli_bytebuf_init(&out);
    CHECK(text != NULL);
    CHECK_EQ(oi_cli_tool_output_bound(text, len, len - 20, NULL, &out),
             OI_OK);
    CHECK(out.data == NULL);
    free(text);
}

TEST(a_cut_without_newlines_keeps_utf8_characters_whole) {
    struct oi_cli_bytebuf out;
    size_t len = 8000;
    char *text = malloc(len);
    const char *marker;

    CHECK(text != NULL);
    for (size_t i = 0; i + 1 < len; i += 2) {
        text[i] = (char)0xc3;
        text[i + 1] = (char)0xa9;
    }
    oi_cli_bytebuf_init(&out);
    CHECK_EQ(oi_cli_tool_output_bound(text, len, 1001, NULL, &out), OI_OK);
    marker = find(&out, "\n[oi: lines ");
    CHECK(marker != NULL);
    CHECK(marker != NULL && (size_t)(marker - out.data) % 2 == 0);
    CHECK(marker != NULL && (unsigned char)marker[-1] == 0xa9);
    CHECK(out.len > 0 && (unsigned char)out.data[out.len - 1] == 0xa9);
    oi_cli_bytebuf_free(&out);
    free(text);
}

int main(void) {
    RUN(output_within_the_limit_is_not_changed);
    RUN(long_output_keeps_whole_lines_around_the_marker);
    RUN(saved_output_holds_the_full_text);
    RUN(output_is_not_cut_when_the_marker_saves_nothing);
    RUN(a_cut_without_newlines_keeps_utf8_characters_whole);
    return oi_test_report();
}
