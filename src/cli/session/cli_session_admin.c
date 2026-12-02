#include "cli/session/cli_sessions.h"
#include "cli/session/cli_sessions_internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cli/session/cli_session_metadata.h"
#include "cli/session/cli_session_metadata_store.h"
#include "oi/sesslog.h"

static void set_error_detail(char **out_error_detail, const char *detail) {
    if (out_error_detail == NULL) {
        return;
    }
    free(*out_error_detail);
    *out_error_detail = strdup(detail);
}

oi_status oi_cli_session_rename(const char *root_override, const char *id,
                                size_t id_len, const char *new_name,
                                size_t new_name_len,
                                char **out_error_detail) {
    struct oi_cli_session_metadata metadata;
    char *root = NULL;
    char *directory = NULL;
    char *metadata_path = NULL;
    int lock_fd;
    time_t now;
    int64_t updated_at;
    oi_status status;

    if (out_error_detail != NULL) {
        *out_error_detail = NULL;
    }
    if (!oi_cli_session_id_is_safe(id, id_len)) {
        set_error_detail(out_error_detail, "invalid session id");
        return OI_ERR_INVAL;
    }
    if (new_name == NULL || new_name_len == 0) {
        set_error_detail(out_error_detail, "a session name cannot be empty");
        return OI_ERR_INVAL;
    }
    if (new_name_len > OI_CLI_SESSION_METADATA_MAX_DISPLAY_NAME) {
        set_error_detail(out_error_detail, "session name is too long");
        return OI_ERR_INVAL;
    }

    status = oi_cli_sessions_root(root_override, &root);
    if (status != OI_OK) {
        return status;
    }
    status = oi_cli_session_resolve(root, id, id_len, &directory);
    free(root);
    if (status != OI_OK) {
        set_error_detail(out_error_detail,
                         status == OI_ERR_NOTFOUND
                             ? "no such session"
                             : "session directory is not usable");
        return status;
    }

    status = oi_cli_sessions_join_path(directory, "metadata.json",
                                       &metadata_path);
    if (status != OI_OK) {
        free(directory);
        return status;
    }
    lock_fd = oi_cli_session_lock_metadata(metadata_path);
    if (lock_fd < 0) {
        set_error_detail(out_error_detail,
                         "could not lock the session metadata cache");
        free(metadata_path);
        free(directory);
        return OI_ERR_IO;
    }

    oi_cli_session_metadata_init(&metadata);
    status = oi_cli_session_load_metadata(directory, id, id_len, &metadata);
    if (status != OI_OK) {
        oi_cli_session_unlock_metadata(lock_fd);
        free(metadata_path);
        free(directory);
        oi_cli_session_metadata_free(&metadata);
        set_error_detail(out_error_detail,
                         status == OI_ERR_PARSE
                             ? "session metadata is missing and its history "
                               "cannot be read, so a name cannot be recorded"
                             : "session metadata could not be read");
        return status == OI_ERR_PARSE ? OI_ERR_IO : status;
    }

    now = time(NULL);
    updated_at = now == (time_t)-1 ? metadata.updated_at : (int64_t)now;
    if (updated_at < metadata.created_at) {
        updated_at = metadata.created_at;
    }
    status = oi_cli_session_metadata_set(
        &metadata, id, id_len, metadata.model.data, metadata.model.len,
        metadata.cwd.data, metadata.cwd.len, new_name, new_name_len,
        metadata.created_at, updated_at);
    if (status != OI_OK) {
        set_error_detail(out_error_detail,
                         "a session name cannot contain control characters");
        oi_cli_session_unlock_metadata(lock_fd);
        free(metadata_path);
        free(directory);
        oi_cli_session_metadata_free(&metadata);
        return OI_ERR_INVAL;
    }

    status = oi_cli_session_metadata_store_write(metadata_path, &metadata);
    if (status != OI_OK) {
        set_error_detail(out_error_detail,
                         "could not write session metadata");
    }
    oi_cli_session_unlock_metadata(lock_fd);
    free(metadata_path);
    free(directory);
    oi_cli_session_metadata_free(&metadata);
    return status;
}

static oi_status refuse_if_busy(const char *directory,
                                char **out_error_detail) {
    char *history_path = NULL;
    oi_status status = oi_cli_session_history_path(directory, &history_path);

    if (status != OI_OK) {
        return status;
    }
    switch (oi_cli_session_probe_lock(history_path)) {
    case OI_CLI_SESSION_LOCK_BUSY:
        set_error_detail(out_error_detail,
                         "session is open in another process");
        status = OI_ERR_EXISTS;
        break;
    case OI_CLI_SESSION_LOCK_UNKNOWN:
        set_error_detail(out_error_detail,
                         "cannot determine whether the session is in use");
        status = OI_ERR_IO;
        break;
    case OI_CLI_SESSION_LOCK_FREE:
    default:
        status = OI_OK;
        break;
    }
    free(history_path);
    return status;
}

static oi_status move_session_directory(const char *source,
                                        const char *destination_parent,
                                        const char *id, size_t id_len,
                                        char **out_error_detail) {
    char terminated[OI_CLI_SESSION_SAFE_ID_MAX_LEN + 1];
    char *destination = NULL;
    oi_status status;

    if (!oi_cli_session_id_is_safe(id, id_len)) {
        return OI_ERR_INVAL;
    }
    memcpy(terminated, id, id_len);
    terminated[id_len] = '\0';
    status = oi_cli_sessions_ensure_directory(destination_parent);
    if (status != OI_OK) {
        set_error_detail(out_error_detail,
                         "could not create the destination directory");
        return status;
    }
    status = oi_cli_sessions_join_path(destination_parent, terminated,
                                       &destination);
    if (status != OI_OK) {
        return status;
    }
    if (rename(source, destination) != 0) {
        if (errno == EXDEV) {
            set_error_detail(
                out_error_detail,
                "the trash directory is on a different filesystem");
        } else {
            set_error_detail(out_error_detail, strerror(errno));
        }
        status = OI_ERR_IO;
    }
    free(destination);
    return status;
}

oi_status oi_cli_session_trash(const char *root_override, const char *id,
                               size_t id_len, const char *current_session_id,
                               char **out_error_detail) {
    char *root = NULL;
    char *trash_root = NULL;
    char *directory = NULL;
    oi_status status;

    if (out_error_detail != NULL) {
        *out_error_detail = NULL;
    }
    if (!oi_cli_session_id_is_safe(id, id_len)) {
        set_error_detail(out_error_detail, "invalid session id");
        return OI_ERR_INVAL;
    }
    if (current_session_id != NULL &&
        strlen(current_session_id) == id_len &&
        memcmp(current_session_id, id, id_len) == 0) {
        set_error_detail(out_error_detail,
                         "cannot trash the active session -- switch away "
                         "from it first");
        return OI_ERR_INVAL;
    }

    status = oi_cli_sessions_root(root_override, &root);
    if (status != OI_OK) {
        return status;
    }
    status = oi_cli_session_resolve(root, id, id_len, &directory);
    if (status != OI_OK) {
        free(root);
        set_error_detail(out_error_detail,
                         status == OI_ERR_NOTFOUND
                             ? "no such session"
                             : "session directory is not usable");
        return status;
    }
    status = refuse_if_busy(directory, out_error_detail);
    if (status == OI_OK) {
        status = oi_cli_sessions_join_path(root, ".trash", &trash_root);
    }
    if (status == OI_OK) {
        status = move_session_directory(directory, trash_root, id, id_len,
                                        out_error_detail);
    }
    free(trash_root);
    free(directory);
    free(root);
    return status;
}

oi_status oi_cli_session_restore_trashed(const char *root_override,
                                         const char *id, size_t id_len,
                                         char **out_error_detail) {
    char *root = NULL;
    char *trash_root = NULL;
    char *directory = NULL;
    char *live_directory = NULL;
    oi_status status;

    if (out_error_detail != NULL) {
        *out_error_detail = NULL;
    }
    if (!oi_cli_session_id_is_safe(id, id_len)) {
        set_error_detail(out_error_detail, "invalid session id");
        return OI_ERR_INVAL;
    }
    status = oi_cli_sessions_root(root_override, &root);
    if (status != OI_OK) {
        return status;
    }
    status = oi_cli_sessions_join_path(root, ".trash", &trash_root);
    if (status != OI_OK) {
        free(root);
        return status;
    }
    status = oi_cli_session_resolve(trash_root, id, id_len, &directory);
    if (status != OI_OK) {
        set_error_detail(out_error_detail,
                         status == OI_ERR_NOTFOUND
                             ? "no trashed session with that id"
                             : "trashed session directory is not usable");
        free(trash_root);
        free(root);
        return status;
    }
    if (oi_cli_session_resolve(root, id, id_len, &live_directory) == OI_OK) {
        free(live_directory);
        set_error_detail(out_error_detail,
                         "a live session with that id already exists");
        free(directory);
        free(trash_root);
        free(root);
        return OI_ERR_EXISTS;
    }
    status = refuse_if_busy(directory, out_error_detail);
    if (status == OI_OK) {
        status = move_session_directory(directory, root, id, id_len,
                                        out_error_detail);
    }
    free(directory);
    free(trash_root);
    free(root);
    return status;
}

static oi_status remove_session_directory(const char *directory,
                                          char **out_error_detail) {
    struct dirent *entry;
    DIR *dir;
    oi_status status = OI_OK;

    dir = opendir(directory);
    if (dir == NULL) {
        set_error_detail(out_error_detail, strerror(errno));
        return OI_ERR_IO;
    }
    while (status == OI_OK && (entry = readdir(dir)) != NULL) {
        char *path = NULL;
        struct stat info;

        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        status = oi_cli_sessions_join_path(directory, entry->d_name, &path);
        if (status != OI_OK) {
            break;
        }
        if (lstat(path, &info) != 0) {
            set_error_detail(out_error_detail, strerror(errno));
            status = OI_ERR_IO;
        } else if (!S_ISREG(info.st_mode)) {
            set_error_detail(out_error_detail,
                             "session directory holds an unexpected entry; "
                             "refusing to delete it");
            status = OI_ERR_IO;
        }
        free(path);
    }
    closedir(dir);
    if (status != OI_OK) {
        return status;
    }

    dir = opendir(directory);
    if (dir == NULL) {
        set_error_detail(out_error_detail, strerror(errno));
        return OI_ERR_IO;
    }
    while (status == OI_OK && (entry = readdir(dir)) != NULL) {
        char *path = NULL;

        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        status = oi_cli_sessions_join_path(directory, entry->d_name, &path);
        if (status != OI_OK) {
            break;
        }
        if (unlink(path) != 0) {
            set_error_detail(out_error_detail, strerror(errno));
            status = OI_ERR_IO;
        }
        free(path);
    }
    closedir(dir);
    if (status == OI_OK && rmdir(directory) != 0) {
        set_error_detail(out_error_detail, strerror(errno));
        status = OI_ERR_IO;
    }
    return status;
}

oi_status oi_cli_session_delete(const char *root_override, const char *id,
                                size_t id_len, char **out_error_detail) {
    char *trash_root = NULL;
    char *directory = NULL;
    oi_status status;

    if (out_error_detail != NULL) {
        *out_error_detail = NULL;
    }
    if (!oi_cli_session_id_is_safe(id, id_len)) {
        set_error_detail(out_error_detail, "invalid session id");
        return OI_ERR_INVAL;
    }
    status = oi_cli_sessions_trash_root(root_override, &trash_root);
    if (status != OI_OK) {
        return status;
    }
    status = oi_cli_session_resolve(trash_root, id, id_len, &directory);
    free(trash_root);
    if (status != OI_OK) {
        set_error_detail(out_error_detail,
                         status == OI_ERR_NOTFOUND
                             ? "no trashed session with that id -- trash it "
                               "first"
                             : "trashed session directory is not usable");
        return status;
    }
    status = refuse_if_busy(directory, out_error_detail);
    if (status == OI_OK) {
        status = remove_session_directory(directory, out_error_detail);
    }
    free(directory);
    return status;
}

static int path_is_inside_root(const char *file_path, const char *root) {
    struct stat root_info;
    char *walk;
    unsigned depth;
    int inside = 0;

    if (stat(root, &root_info) != 0) {
        return 0;
    }
    walk = strdup(file_path);
    if (walk == NULL) {
        return 0;
    }
    {
        char *slash = strrchr(walk, '/');
        if (slash == NULL) {
            free(walk);
            walk = strdup(".");
        } else if (slash == walk) {
            walk[1] = '\0';
        } else {
            *slash = '\0';
        }
        if (walk == NULL) {
            return 0;
        }
    }

    for (depth = 0; depth < 256u; depth++) {
        struct stat info;
        struct stat parent_info;
        char *parent = NULL;

        if (stat(walk, &info) != 0) {
            break;
        }
        if (info.st_dev == root_info.st_dev &&
            info.st_ino == root_info.st_ino) {
            inside = 1;
            break;
        }
        if (oi_cli_sessions_join_path(walk, "..", &parent) != OI_OK) {
            break;
        }
        if (stat(parent, &parent_info) != 0) {
            free(parent);
            break;
        }
        if (parent_info.st_dev == info.st_dev &&
            parent_info.st_ino == info.st_ino) {
            free(parent);
            break;
        }
        free(walk);
        walk = parent;
    }
    free(walk);
    return inside;
}

static oi_status create_scratch_file(const char *root, char **out_path,
                                     int *out_fd,
                                     char **out_error_detail) {
    unsigned attempt;

    for (attempt = 0; attempt < 64u; attempt++) {
        char name[64];
        char *path = NULL;
        oi_status status;
        int fd;

        snprintf(name, sizeof name, ".import-%ld-%u.tmp", (long)getpid(),
                 attempt);
        status = oi_cli_sessions_join_path(root, name, &path);
        if (status != OI_OK) {
            return status;
        }
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0) {
            *out_path = path;
            *out_fd = fd;
            return OI_OK;
        }
        free(path);
        if (errno != EEXIST) {
            set_error_detail(out_error_detail, strerror(errno));
            return OI_ERR_IO;
        }
    }
    set_error_detail(out_error_detail,
                     "could not create a scratch file for the import");
    return OI_ERR_EXISTS;
}

static oi_status copy_into_fd(const char *source, int out_fd,
                              char **out_error_detail) {
    char buffer[65536];
    int in_fd;
    oi_status status = OI_OK;

    in_fd = open(source, O_RDONLY | O_CLOEXEC);
    if (in_fd < 0) {
        set_error_detail(out_error_detail, strerror(errno));
        return OI_ERR_IO;
    }
    for (;;) {
        ssize_t read_bytes = read(in_fd, buffer, sizeof buffer);
        size_t written = 0;

        if (read_bytes == 0) {
            break;
        }
        if (read_bytes < 0) {
            if (errno == EINTR) {
                continue;
            }
            set_error_detail(out_error_detail, strerror(errno));
            status = OI_ERR_IO;
            break;
        }
        while (written < (size_t)read_bytes) {
            ssize_t wrote = write(out_fd, buffer + written,
                                  (size_t)read_bytes - written);
            if (wrote > 0) {
                written += (size_t)wrote;
            } else if (wrote < 0 && errno == EINTR) {
                continue;
            } else {
                set_error_detail(out_error_detail, strerror(errno));
                status = OI_ERR_IO;
                break;
            }
        }
        if (status != OI_OK) {
            break;
        }
    }
    close(in_fd);
    return status;
}

static oi_status validate_session_log(const char *path) {
    struct oi_cli_history_store store;
    struct oi_cli_history_replay_state state;
    oi_sesslog *log = NULL;
    oi_status status = oi_sesslog_open(path, &log);

    if (status != OI_OK) {
        return status;
    }
    oi_cli_history_store_init(&store);
    oi_cli_history_replay_state_init(&state);
    status = oi_cli_history_store_load(log, &store, &state);
    oi_cli_history_store_free(&store);
    oi_cli_history_replay_state_free(&state);
    oi_sesslog_close(log);
    return status;
}

oi_status oi_cli_session_import(const char *root_override,
                                const char *source_path,
                                size_t source_path_len, char **out_new_id,
                                char **out_error_detail) {
    struct oi_cli_session_location location;
    char *source = NULL;
    char *root = NULL;
    char *scratch_path = NULL;
    int scratch_fd = -1;
    struct stat info;
    oi_status status;

    if (out_error_detail != NULL) {
        *out_error_detail = NULL;
    }
    if (source_path == NULL || source_path_len == 0 || out_new_id == NULL) {
        set_error_detail(out_error_detail, "no path given");
        return OI_ERR_INVAL;
    }
    source = malloc(source_path_len + 1);
    if (source == NULL) {
        return OI_ERR_NOMEM;
    }
    memcpy(source, source_path, source_path_len);
    source[source_path_len] = '\0';

    if (lstat(source, &info) != 0) {
        set_error_detail(out_error_detail, strerror(errno));
        free(source);
        return errno == ENOENT ? OI_ERR_NOTFOUND : OI_ERR_IO;
    }
    if (!S_ISREG(info.st_mode)) {
        set_error_detail(out_error_detail,
                         S_ISLNK(info.st_mode)
                             ? "refusing to import a symlink"
                             : "not a regular file");
        free(source);
        return OI_ERR_INVAL;
    }

    status = oi_cli_sessions_root(root_override, &root);
    if (status != OI_OK) {
        free(source);
        return status;
    }
    if (path_is_inside_root(source, root)) {
        set_error_detail(
            out_error_detail,
            "that file is already an oi-managed session; use /session "
            "switch instead");
        free(root);
        free(source);
        return OI_ERR_INVAL;
    }

    status = oi_cli_sessions_ensure_directory(root);
    if (status == OI_OK) {
        status = create_scratch_file(root, &scratch_path, &scratch_fd,
                                    out_error_detail);
    }
    free(root);
    if (status != OI_OK) {
        free(source);
        return status;
    }

    status = copy_into_fd(source, scratch_fd, out_error_detail);
    free(source);
    if (close(scratch_fd) != 0 && status == OI_OK) {
        set_error_detail(out_error_detail, strerror(errno));
        status = OI_ERR_IO;
    }
    if (status != OI_OK) {
        unlink(scratch_path);
        free(scratch_path);
        return status;
    }
    if (validate_session_log(scratch_path) != OI_OK) {
        set_error_detail(out_error_detail, "not a valid oi session log");
        unlink(scratch_path);
        free(scratch_path);
        return OI_ERR_PARSE;
    }

    oi_cli_session_location_init(&location);
    status = oi_cli_session_location_create(root_override, &location);
    if (status != OI_OK) {
        set_error_detail(out_error_detail,
                         "could not create a new session directory");
        unlink(scratch_path);
        free(scratch_path);
        return status;
    }
    if (rename(scratch_path, location.history_path) != 0) {
        set_error_detail(out_error_detail, strerror(errno));
        unlink(scratch_path);
        rmdir(location.directory);
        oi_cli_session_location_free(&location);
        free(scratch_path);
        return OI_ERR_IO;
    }
    free(scratch_path);

    *out_new_id = location.id;
    location.id = NULL;
    oi_cli_session_location_free(&location);
    return OI_OK;
}
