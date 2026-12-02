#include "cli/session/cli_sessions.h"
#include "cli/session/cli_sessions_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cli/session/cli_session_metadata.h"
#include "cli/session/cli_session_metadata_store.h"
#include "oi/sesslog.h"

#define OI_CLI_SESSION_ID_CAP 64U

static const char session_history_name[] = "history.oilog";

oi_status oi_cli_sessions_join_path(const char *left, const char *right,
                                           char **out_path) {
    size_t left_len;
    size_t right_len;
    int needs_separator;
    size_t len;
    char *path;

    if (left == NULL || left[0] == '\0' || right == NULL ||
        right[0] == '\0' || out_path == NULL) {
        return OI_ERR_INVAL;
    }
    left_len = strlen(left);
    right_len = strlen(right);
    needs_separator = left[left_len - 1] != '/';
    if (right_len > (size_t)-1 - left_len - (size_t)needs_separator - 1) {
        return OI_ERR_NOMEM;
    }
    len = left_len + (size_t)needs_separator + right_len;
    path = malloc(len + 1);
    if (path == NULL) {
        return OI_ERR_NOMEM;
    }
    memcpy(path, left, left_len);
    if (needs_separator) {
        path[left_len] = '/';
    }
    memcpy(path + left_len + (size_t)needs_separator, right, right_len);
    path[len] = '\0';
    *out_path = path;
    return OI_OK;
}

oi_status oi_cli_sessions_ensure_directory(const char *path) {
    char *copy;
    char *cursor;

    if (path == NULL || path[0] == '\0') {
        return OI_ERR_INVAL;
    }
    copy = strdup(path);
    if (copy == NULL) {
        return OI_ERR_NOMEM;
    }
    cursor = copy + (copy[0] == '/' ? 1 : 0);
    for (;;) {
        char saved;
        struct stat info;

        while (*cursor != '/' && *cursor != '\0') {
            cursor++;
        }
        saved = *cursor;
        *cursor = '\0';
        if (copy[0] != '\0') {
            if (mkdir(copy, 0700) != 0 && errno != EEXIST) {
                free(copy);
                return OI_ERR_IO;
            }
            if (stat(copy, &info) != 0 || !S_ISDIR(info.st_mode)) {
                free(copy);
                return OI_ERR_IO;
            }
        }
        *cursor = saved;
        if (saved == '\0') {
            break;
        }
        cursor++;
    }
    free(copy);
    return OI_OK;
}

static oi_status home_root(char **out_root) {
    const char *home = getenv("HOME");
    char *base = NULL;
    oi_status status;

    if (home == NULL || home[0] == '\0') {
        return OI_ERR_NOTFOUND;
    }
    status = oi_cli_sessions_join_path(home, ".local/state", &base);
    if (status == OI_OK) {
        status = oi_cli_sessions_join_path(base, "oi/sessions", out_root);
    }
    free(base);
    return status;
}

void oi_cli_session_location_init(
    struct oi_cli_session_location *location) {
    if (location == NULL) {
        return;
    }
    location->id = NULL;
    location->directory = NULL;
    location->history_path = NULL;
    location->metadata_path = NULL;
}

void oi_cli_session_location_free(
    struct oi_cli_session_location *location) {
    if (location == NULL) {
        return;
    }
    free(location->id);
    free(location->directory);
    free(location->history_path);
    free(location->metadata_path);
    oi_cli_session_location_init(location);
}

oi_status oi_cli_session_metadata_path_for_log(
    const char *log_path, int is_private_directory,
    char **out_metadata_path) {
    if (log_path == NULL || out_metadata_path == NULL) {
        return OI_ERR_INVAL;
    }
    if (is_private_directory) {
        static const char name[] = "metadata.json";
        const char *slash = strrchr(log_path, '/');
        size_t dir_len = slash == NULL ? 0 : (size_t)(slash - log_path) + 1;
        char *path = malloc(dir_len + sizeof name);
        if (path == NULL) {
            return OI_ERR_NOMEM;
        }
        if (dir_len > 0) {
            memcpy(path, log_path, dir_len);
        }
        memcpy(path + dir_len, name, sizeof name);
        *out_metadata_path = path;
        return OI_OK;
    }
    {
        static const char suffix[] = ".oilog";
        static const char meta_suffix[] = ".metadata.json";
        size_t suffix_len = sizeof suffix - 1;
        size_t log_len = strlen(log_path);
        size_t stem_len;
        char *path;
        if (log_len <= suffix_len ||
            strcmp(log_path + log_len - suffix_len, suffix) != 0) {
            return OI_ERR_INVAL;
        }
        stem_len = log_len - suffix_len;
        path = malloc(stem_len + sizeof meta_suffix);
        if (path == NULL) {
            return OI_ERR_NOMEM;
        }
        memcpy(path, log_path, stem_len);
        memcpy(path + stem_len, meta_suffix, sizeof meta_suffix);
        *out_metadata_path = path;
        return OI_OK;
    }
}

oi_status oi_cli_sessions_default_root(char **out_root) {
    if (out_root == NULL) {
        return OI_ERR_INVAL;
    }
    {
        const char *xdg = getenv("XDG_STATE_HOME");
        if (xdg != NULL && xdg[0] == '/') {
            return oi_cli_sessions_join_path(xdg, "oi/sessions", out_root);
        }
    }
    return home_root(out_root);
}

int oi_cli_session_id_is_safe(const char *id, size_t id_len) {
    size_t index;

    if (id == NULL || id_len == 0 ||
        id_len > OI_CLI_SESSION_SAFE_ID_MAX_LEN) {
        return 0;
    }
    for (index = 0; index < id_len; index++) {
        unsigned char byte = (unsigned char)id[index];
        int allowed = (byte >= 'A' && byte <= 'Z') ||
                      (byte >= 'a' && byte <= 'z') ||
                      (byte >= '0' && byte <= '9') || byte == '_' ||
                      byte == '-';
        if (!allowed) {
            return 0;
        }
    }
    return 1;
}

oi_status oi_cli_session_resolve(const char *root, const char *id,
                                 size_t id_len, char **out_directory) {
    char terminated[OI_CLI_SESSION_SAFE_ID_MAX_LEN + 1];
    char *directory = NULL;
    struct stat info;
    oi_status status;

    if (root == NULL || root[0] == '\0' || out_directory == NULL ||
        !oi_cli_session_id_is_safe(id, id_len)) {
        return OI_ERR_INVAL;
    }
    memcpy(terminated, id, id_len);
    terminated[id_len] = '\0';

    status = oi_cli_sessions_join_path(root, terminated, &directory);
    if (status != OI_OK) {
        return status;
    }
    if (lstat(directory, &info) != 0) {
        status = (errno == ENOENT || errno == ENOTDIR) ? OI_ERR_NOTFOUND
                                                       : OI_ERR_IO;
        free(directory);
        return status;
    }
    if (!S_ISDIR(info.st_mode)) {
        free(directory);
        return OI_ERR_INVAL;
    }
    *out_directory = directory;
    return OI_OK;
}

oi_status oi_cli_sessions_root(const char *root_override, char **out_root) {
    if (out_root == NULL) {
        return OI_ERR_INVAL;
    }
    if (root_override != NULL) {
        if (root_override[0] == '\0') {
            return OI_ERR_INVAL;
        }
        *out_root = strdup(root_override);
        return *out_root == NULL ? OI_ERR_NOMEM : OI_OK;
    }
    return oi_cli_sessions_default_root(out_root);
}

oi_status oi_cli_session_history_path(const char *directory,
                                      char **out_history_path) {
    if (directory == NULL || out_history_path == NULL) {
        return OI_ERR_INVAL;
    }
    return oi_cli_sessions_join_path(directory, session_history_name,
                                     out_history_path);
}

oi_status oi_cli_sessions_trash_root(const char *root_override,
                                            char **out_trash_root) {
    char *root = NULL;
    oi_status status = oi_cli_sessions_root(root_override, &root);

    if (status != OI_OK) {
        return status;
    }
    status = oi_cli_sessions_join_path(root, ".trash", out_trash_root);
    free(root);
    return status;
}

int oi_cli_session_lock_metadata(const char *metadata_path) {
    static const char suffix[] = ".lock";
    size_t len = strlen(metadata_path);
    char *lock_path = malloc(len + sizeof suffix);
    struct stat info;
    int fd;

    if (lock_path == NULL) {
        return -1;
    }
    memcpy(lock_path, metadata_path, len);
    memcpy(lock_path + len, suffix, sizeof suffix);
    fd = open(lock_path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    free(lock_path);
    if (fd < 0) {
        return -1;
    }
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
        close(fd);
        return -1;
    }
    while (flock(fd, LOCK_EX) != 0) {
        if (errno != EINTR) {
            close(fd);
            return -1;
        }
    }
    return fd;
}

void oi_cli_session_unlock_metadata(int fd) {
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
}

enum oi_cli_session_lock_state oi_cli_session_probe_lock(
    const char *history_path) {
    enum oi_cli_session_lock_state state;
    int fd = open(history_path, O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        return errno == ENOENT ? OI_CLI_SESSION_LOCK_FREE
                               : OI_CLI_SESSION_LOCK_UNKNOWN;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
        flock(fd, LOCK_UN);
        state = OI_CLI_SESSION_LOCK_FREE;
    } else {
        state = (errno == EWOULDBLOCK || errno == EAGAIN)
                    ? OI_CLI_SESSION_LOCK_BUSY
                    : OI_CLI_SESSION_LOCK_UNKNOWN;
    }
    close(fd);
    return state;
}

static void rebuild_from_history(const char *history_path,
                                 struct oi_cli_string *out_model,
                                 struct oi_cli_string *out_cwd,
                                 int64_t *out_created_at,
                                 int64_t *out_updated_at) {
    struct oi_cli_history_store store;
    struct oi_cli_history_replay_state state;
    oi_sesslog *log = NULL;
    struct stat info;

    if (stat(history_path, &info) == 0) {
        if (*out_created_at == 0) {
            *out_created_at = (int64_t)info.st_mtime;
        }
        if (*out_updated_at == 0) {
            *out_updated_at = (int64_t)info.st_mtime;
        }
    }
    if (oi_sesslog_open(history_path, &log) != OI_OK) {
        return;
    }
    oi_cli_history_store_init(&store);
    oi_cli_history_replay_state_init(&state);
    if (oi_cli_history_store_load(log, &store, &state) == OI_OK) {
        if (state.last_model.data != NULL) {
            (void)oi_cli_string_set(out_model, state.last_model.data,
                                    state.last_model.len);
        }
        if (state.last_cwd.data != NULL) {
            (void)oi_cli_string_set(out_cwd, state.last_cwd.data,
                                    state.last_cwd.len);
        }
    }
    oi_cli_history_store_free(&store);
    oi_cli_history_replay_state_free(&state);
    oi_sesslog_close(log);
}

void oi_cli_session_list_init(struct oi_cli_session_list *list) {
    if (list != NULL) {
        list->entries = NULL;
        list->len = 0;
        list->cap = 0;
    }
}

void oi_cli_session_list_free(struct oi_cli_session_list *list) {
    size_t index;

    if (list == NULL) {
        return;
    }
    for (index = 0; index < list->len; index++) {
        free(list->entries[index].id);
        oi_cli_string_free(&list->entries[index].display_name);
        oi_cli_string_free(&list->entries[index].model);
        oi_cli_string_free(&list->entries[index].cwd);
    }
    free(list->entries);
    oi_cli_session_list_init(list);
}

static oi_status session_list_reserve(struct oi_cli_session_list *list) {
    struct oi_cli_session_list_entry *entries;
    size_t cap;

    if (list->len != list->cap) {
        return OI_OK;
    }
    cap = list->cap == 0 ? 8 : list->cap;
    if (list->cap != 0) {
        if (cap > SIZE_MAX / 2) {
            return OI_ERR_NOMEM;
        }
        cap *= 2;
    }
    if (cap > SIZE_MAX / sizeof *entries) {
        return OI_ERR_NOMEM;
    }
    entries = realloc(list->entries, cap * sizeof *entries);
    if (entries == NULL) {
        return OI_ERR_NOMEM;
    }
    list->entries = entries;
    list->cap = cap;
    return OI_OK;
}

static oi_status describe_session(const char *id, const char *directory,
                                  struct oi_cli_session_list_entry *out) {
    struct oi_cli_session_metadata metadata;
    char *history_path = NULL;
    char *metadata_path = NULL;
    oi_status status;

    memset(out, 0, sizeof *out);
    out->id = strdup(id);
    if (out->id == NULL) {
        return OI_ERR_NOMEM;
    }
    status = oi_cli_sessions_join_path(directory, session_history_name,
                                       &history_path);
    if (status == OI_OK) {
        status = oi_cli_sessions_join_path(directory, "metadata.json",
                                       &metadata_path);
    }
    if (status != OI_OK) {
        free(history_path);
        free(out->id);
        out->id = NULL;
        return status;
    }

    out->lock_state = oi_cli_session_probe_lock(history_path);

    oi_cli_session_metadata_init(&metadata);
    if (oi_cli_session_metadata_store_read(metadata_path, &metadata) ==
            OI_OK &&
        metadata.session_id.len == strlen(id) &&
        memcmp(metadata.session_id.data, id, metadata.session_id.len) == 0) {
        if (metadata.display_name.len > 0) {
            (void)oi_cli_string_set(&out->display_name,
                                    metadata.display_name.data,
                                    metadata.display_name.len);
        }
        (void)oi_cli_string_set(&out->model, metadata.model.data,
                                metadata.model.len);
        (void)oi_cli_string_set(&out->cwd, metadata.cwd.data,
                                metadata.cwd.len);
        out->created_at = metadata.created_at;
        out->updated_at = metadata.updated_at;
    } else {
        out->degraded = 1;
        if (out->lock_state != OI_CLI_SESSION_LOCK_BUSY) {
            rebuild_from_history(history_path, &out->model, &out->cwd,
                                 &out->created_at, &out->updated_at);
        }
    }
    oi_cli_session_metadata_free(&metadata);
    free(history_path);
    free(metadata_path);
    return OI_OK;
}

static int compare_entries(const void *left, const void *right) {
    const struct oi_cli_session_list_entry *a = left;
    const struct oi_cli_session_list_entry *b = right;

    if (a->updated_at != b->updated_at) {
        return a->updated_at > b->updated_at ? -1 : 1;
    }
    return strcmp(b->id, a->id);
}

static oi_status enumerate_directory(const char *root,
                                     struct oi_cli_session_list *out_list) {
    struct oi_cli_session_list list;
    struct dirent *entry;
    DIR *dir;
    oi_status status;

    dir = opendir(root);
    if (dir == NULL) {
        if (errno == ENOENT || errno == ENOTDIR) {
            oi_cli_session_list_free(out_list);
            oi_cli_session_list_init(out_list);
            return OI_OK;
        }
        return OI_ERR_IO;
    }

    oi_cli_session_list_init(&list);
    while ((entry = readdir(dir)) != NULL) {
        char *directory = NULL;

        if (!oi_cli_session_id_is_safe(entry->d_name,
                                       strlen(entry->d_name))) {
            continue;
        }
        if (oi_cli_session_resolve(root, entry->d_name,
                                   strlen(entry->d_name),
                                   &directory) != OI_OK) {
            continue;
        }
        status = session_list_reserve(&list);
        if (status == OI_OK) {
            status = describe_session(entry->d_name, directory,
                                      &list.entries[list.len]);
            if (status == OI_OK) {
                list.len++;
            }
        }
        free(directory);
        if (status != OI_OK) {
            closedir(dir);
            oi_cli_session_list_free(&list);
            return status;
        }
    }
    closedir(dir);

    if (list.len > 1) {
        qsort(list.entries, list.len, sizeof *list.entries, compare_entries);
    }
    oi_cli_session_list_free(out_list);
    *out_list = list;
    return OI_OK;
}

oi_status oi_cli_sessions_enumerate(const char *root_override,
                                    struct oi_cli_session_list *out_list) {
    char *root = NULL;
    oi_status status;

    if (out_list == NULL) {
        return OI_ERR_INVAL;
    }
    status = oi_cli_sessions_root(root_override, &root);
    if (status != OI_OK) {
        return status;
    }
    status = enumerate_directory(root, out_list);
    free(root);
    return status;
}

oi_status oi_cli_sessions_enumerate_trash(
    const char *root_override, struct oi_cli_session_list *out_list) {
    char *trash_root = NULL;
    oi_status status;

    if (out_list == NULL) {
        return OI_ERR_INVAL;
    }
    status = oi_cli_sessions_trash_root(root_override, &trash_root);
    if (status != OI_OK) {
        return status;
    }
    status = enumerate_directory(trash_root, out_list);
    free(trash_root);
    return status;
}

oi_status oi_cli_session_location_create(
    const char *root_override,
    struct oi_cli_session_location *out_location) {
    struct oi_cli_session_location location;
    char *root = NULL;
    struct tm time_parts;
    time_t now;
    unsigned attempt;
    oi_status status;

    if (out_location == NULL ||
        (root_override != NULL && root_override[0] == '\0')) {
        return OI_ERR_INVAL;
    }
    oi_cli_session_location_init(&location);
    if (root_override != NULL) {
        root = strdup(root_override);
        status = root == NULL ? OI_ERR_NOMEM : OI_OK;
    } else {
        status = oi_cli_sessions_default_root(&root);
    }
    if (status != OI_OK) {
        return status;
    }
    status = oi_cli_sessions_ensure_directory(root);
    if (status != OI_OK) {
        free(root);
        return status;
    }

    now = time(NULL);
    if (now == (time_t)-1 || localtime_r(&now, &time_parts) == NULL) {
        free(root);
        return OI_ERR_IO;
    }
    for (attempt = 0; attempt < 1000; attempt++) {
        char id[OI_CLI_SESSION_ID_CAP];
        int id_len = snprintf(
            id, sizeof id, "%04d%02d%02d-%02d%02d%02d-%ld-%03u",
            time_parts.tm_year + 1900, time_parts.tm_mon + 1,
            time_parts.tm_mday, time_parts.tm_hour, time_parts.tm_min,
            time_parts.tm_sec, (long)getpid(), attempt);

        if (id_len < 0 || (size_t)id_len >= sizeof id) {
            status = OI_ERR_IO;
            break;
        }
        free(location.id);
        free(location.directory);
        location.id = strdup(id);
        location.directory = NULL;
        if (location.id == NULL) {
            status = OI_ERR_NOMEM;
            break;
        }
        status = oi_cli_sessions_join_path(root, id, &location.directory);
        if (status != OI_OK) {
            break;
        }
        if (mkdir(location.directory, 0700) == 0) {
            status = oi_cli_sessions_join_path(location.directory,
                                               "history.oilog",
                                               &location.history_path);
            break;
        }
        if (errno != EEXIST) {
            status = OI_ERR_IO;
            break;
        }
    }
    free(root);
    if (status != OI_OK || location.history_path == NULL) {
        oi_cli_session_location_free(&location);
        return status == OI_OK ? OI_ERR_EXISTS : status;
    }
    status = oi_cli_session_metadata_path_for_log(
        location.history_path, 1, &location.metadata_path);
    if (status != OI_OK) {
        oi_cli_session_location_free(&location);
        return status;
    }
    *out_location = location;
    return OI_OK;
}

oi_status oi_cli_session_load_metadata(
    const char *directory, const char *id, size_t id_len,
    struct oi_cli_session_metadata *out_metadata) {
    struct oi_cli_session_metadata cached;
    struct oi_cli_string model;
    struct oi_cli_string cwd;
    char *history_path = NULL;
    char *metadata_path = NULL;
    int64_t created_at = 0;
    int64_t updated_at = 0;
    oi_status status;

    status = oi_cli_sessions_join_path(directory, session_history_name,
                                       &history_path);
    if (status == OI_OK) {
        status = oi_cli_sessions_join_path(directory, "metadata.json",
                                       &metadata_path);
    }
    if (status != OI_OK) {
        free(history_path);
        return status;
    }

    oi_cli_session_metadata_init(&cached);
    if (oi_cli_session_metadata_store_read(metadata_path, &cached) == OI_OK &&
        cached.session_id.len == id_len &&
        memcmp(cached.session_id.data, id, id_len) == 0) {
        free(history_path);
        free(metadata_path);
        *out_metadata = cached;
        return OI_OK;
    }
    oi_cli_session_metadata_free(&cached);

    memset(&model, 0, sizeof model);
    memset(&cwd, 0, sizeof cwd);
    rebuild_from_history(history_path, &model, &cwd, &created_at,
                         &updated_at);
    if (model.len == 0 || cwd.len == 0) {
        status = OI_ERR_PARSE;
    } else {
        status = oi_cli_session_metadata_set(out_metadata, id, id_len,
                                            model.data, model.len, cwd.data,
                                            cwd.len, NULL, 0, created_at,
                                            updated_at < created_at
                                                ? created_at
                                                : updated_at);
    }
    oi_cli_string_free(&model);
    oi_cli_string_free(&cwd);
    free(history_path);
    free(metadata_path);
    return status;
}

