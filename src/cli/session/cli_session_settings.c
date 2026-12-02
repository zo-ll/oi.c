#include "cli/session/cli_sessions.h"
#include "cli/session/cli_sessions_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cli/session/cli_session_metadata.h"
#include "cli/session/cli_session_metadata_store.h"

void oi_cli_session_restore_init(struct oi_cli_session_restore *restore) {
    if (restore != NULL) {
        memset(restore, 0, sizeof *restore);
    }
}

void oi_cli_session_restore_free(struct oi_cli_session_restore *restore) {
    if (restore == NULL) {
        return;
    }
    oi_cli_string_free(&restore->model);
    oi_cli_string_free(&restore->cwd);
    memset(restore, 0, sizeof *restore);
}

static int directory_exists(const char *path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static oi_status append_setting_record(
    struct oi_cli_history_store *store,
    struct oi_cli_history_replay_state *state,
    enum oi_cli_history_session_setting_field field, const char *value,
    size_t value_len) {
    struct oi_cli_history_record record;
    oi_status status;
    oi_cli_history_record_init(&record);
    status = oi_cli_history_record_set_session_setting(
        &record, state->next_record_id, field, value, value_len);
    if (status == OI_OK) {
        status = oi_cli_history_store_append(store, &record, state);
    }
    oi_cli_history_record_free(&record);
    return status;
}

static void refresh_metadata(const char *metadata_path,
                             const char *session_id, const char *model,
                             size_t model_len, const char *cwd,
                             size_t cwd_len, int64_t created_at_fallback,
                             FILE *diagnostics) {
    struct oi_cli_session_metadata metadata;
    struct oi_cli_session_metadata existing;
    const char *display_name = NULL;
    size_t display_name_len = 0;
    int64_t created_at = created_at_fallback;
    int lock_fd;
    oi_status status;
    time_t now;
    int64_t updated_at;

    lock_fd = oi_cli_session_lock_metadata(metadata_path);
    if (lock_fd < 0) {
        if (diagnostics != NULL) {
            fprintf(diagnostics,
                    "oi: skipped refreshing session metadata: could not lock "
                    "the cache\n");
        }
        return;
    }
    now = time(NULL);
    updated_at = now == (time_t)-1 ? created_at : (int64_t)now;

    oi_cli_session_metadata_init(&existing);
    if (oi_cli_session_metadata_store_read(metadata_path, &existing) ==
            OI_OK &&
        existing.session_id.len == strlen(session_id) &&
        memcmp(existing.session_id.data, session_id,
               existing.session_id.len) == 0) {
        created_at = existing.created_at;
        if (existing.display_name.len > 0) {
            display_name = existing.display_name.data;
            display_name_len = existing.display_name.len;
        }
    }
    if (updated_at < created_at) {
        updated_at = created_at;
    }

    oi_cli_session_metadata_init(&metadata);
    status = oi_cli_session_metadata_set(
        &metadata, session_id, strlen(session_id), model, model_len, cwd,
        cwd_len, display_name, display_name_len, created_at, updated_at);
    if (status == OI_OK) {
        status = oi_cli_session_metadata_store_write(metadata_path,
                                                      &metadata);
    }
    if (status != OI_OK && diagnostics != NULL) {
        fprintf(diagnostics,
                "oi: failed to write session metadata (status=%d)\n",
                (int)status);
    }
    oi_cli_session_metadata_free(&metadata);
    oi_cli_session_metadata_free(&existing);
    oi_cli_session_unlock_metadata(lock_fd);
}

oi_status oi_cli_session_restore_settings(
    struct oi_cli_history_store *store,
    struct oi_cli_history_replay_state *state, const char *metadata_path,
    const char *session_id, int is_new_session, const char *explicit_model,
    const char *default_model, const char *default_cwd, FILE *diagnostics,
    struct oi_cli_session_restore *out_restore) {
    struct oi_cli_session_metadata meta;
    int metadata_valid = 0;
    int64_t created_at;
    time_t now;
    const char *resolved_model;
    size_t resolved_model_len;
    const char *resolved_cwd;
    size_t resolved_cwd_len;
    oi_status status;

    if (store == NULL || state == NULL || metadata_path == NULL ||
        session_id == NULL || default_model == NULL ||
        default_model[0] == '\0' || default_cwd == NULL ||
        default_cwd[0] == '\0' || out_restore == NULL) {
        return OI_ERR_INVAL;
    }
    oi_cli_session_restore_init(out_restore);
    oi_cli_session_metadata_init(&meta);

    if (!is_new_session) {
        oi_status read_status =
            oi_cli_session_metadata_store_read(metadata_path, &meta);
        if (read_status == OI_OK) {
            if (meta.session_id.len == strlen(session_id) &&
                memcmp(meta.session_id.data, session_id,
                       meta.session_id.len) == 0) {
                metadata_valid = 1;
            } else {
                out_restore->metadata_missing_or_corrupt = 1;
                if (diagnostics != NULL) {
                    fprintf(diagnostics,
                            "oi: session metadata belongs to a different "
                            "session id; rebuilding from history\n");
                }
            }
        } else if (read_status == OI_ERR_NOTFOUND) {
            out_restore->metadata_missing_or_corrupt = 1;
            if (diagnostics != NULL) {
                fprintf(diagnostics,
                        "oi: session metadata missing; rebuilding from "
                        "history\n");
            }
        } else if (read_status == OI_ERR_PARSE) {
            out_restore->metadata_missing_or_corrupt = 1;
            if (diagnostics != NULL) {
                fprintf(diagnostics,
                        "oi: session metadata malformed; rebuilding from "
                        "history\n");
            }
        } else {
            oi_cli_session_metadata_free(&meta);
            return read_status;
        }
    }

    if (explicit_model != NULL) {
        resolved_model = explicit_model;
        resolved_model_len = strlen(explicit_model);
        out_restore->model_origin = OI_CLI_SESSION_MODEL_EXPLICIT;
    } else if (state->last_model.data != NULL) {
        resolved_model = state->last_model.data;
        resolved_model_len = state->last_model.len;
        out_restore->model_origin = OI_CLI_SESSION_MODEL_HISTORY;
    } else if (metadata_valid && meta.model.len > 0) {
        resolved_model = meta.model.data;
        resolved_model_len = meta.model.len;
        out_restore->model_origin = OI_CLI_SESSION_MODEL_METADATA;
    } else {
        resolved_model = default_model;
        resolved_model_len = strlen(default_model);
        out_restore->model_origin = OI_CLI_SESSION_MODEL_DEFAULT;
    }

    if (state->last_cwd.data != NULL) {
        resolved_cwd = state->last_cwd.data;
        resolved_cwd_len = state->last_cwd.len;
    } else if (metadata_valid && meta.cwd.len > 0) {
        resolved_cwd = meta.cwd.data;
        resolved_cwd_len = meta.cwd.len;
    } else {
        resolved_cwd = default_cwd;
        resolved_cwd_len = strlen(default_cwd);
    }

    if (!directory_exists(resolved_cwd)) {
        out_restore->cwd_fallback_applied = 1;
        if (diagnostics != NULL) {
            fprintf(diagnostics,
                    "oi: session working directory \"%s\" is no longer "
                    "available; using \"%s\"\n",
                    resolved_cwd, default_cwd);
        }
        resolved_cwd = default_cwd;
        resolved_cwd_len = strlen(default_cwd);
    }
    if (chdir(resolved_cwd) != 0) {
        oi_cli_session_metadata_free(&meta);
        return OI_ERR_IO;
    }

    now = time(NULL);
    created_at = metadata_valid ? meta.created_at
                                : (now == (time_t)-1 ? 0 : (int64_t)now);

    status = oi_cli_string_set(&out_restore->model, resolved_model,
                               resolved_model_len);
    if (status == OI_OK) {
        status = oi_cli_string_set(&out_restore->cwd, resolved_cwd,
                                   resolved_cwd_len);
    }
    oi_cli_session_metadata_free(&meta);
    if (status != OI_OK) {
        return status;
    }

    if (is_new_session) {
        status = append_setting_record(
            store, state, OI_CLI_HISTORY_SESSION_SETTING_MODEL,
            out_restore->model.data, out_restore->model.len);
        if (status == OI_OK) {
            status = append_setting_record(
                store, state, OI_CLI_HISTORY_SESSION_SETTING_CWD,
                out_restore->cwd.data, out_restore->cwd.len);
        }
    } else {
        int model_changed =
            state->last_model.data == NULL ||
            state->last_model.len != out_restore->model.len ||
            memcmp(state->last_model.data, out_restore->model.data,
                   out_restore->model.len) != 0;
        int cwd_changed =
            state->last_cwd.data == NULL ||
            state->last_cwd.len != out_restore->cwd.len ||
            memcmp(state->last_cwd.data, out_restore->cwd.data,
                   out_restore->cwd.len) != 0;
        status = OI_OK;
        if (model_changed) {
            status = append_setting_record(
                store, state, OI_CLI_HISTORY_SESSION_SETTING_MODEL,
                out_restore->model.data, out_restore->model.len);
        }
        if (status == OI_OK && cwd_changed) {
            status = append_setting_record(
                store, state, OI_CLI_HISTORY_SESSION_SETTING_CWD,
                out_restore->cwd.data, out_restore->cwd.len);
        }
    }
    if (status != OI_OK) {
        return status;
    }

    refresh_metadata(metadata_path, session_id, out_restore->model.data,
                     out_restore->model.len, out_restore->cwd.data,
                     out_restore->cwd.len, created_at, diagnostics);
    return OI_OK;
}

oi_status oi_cli_session_apply_setting(
    struct oi_cli_history_store *store,
    struct oi_cli_history_replay_state *state, const char *metadata_path,
    const char *session_id,
    enum oi_cli_history_session_setting_field field, const char *value,
    size_t value_len) {
    oi_status status;
    int64_t created_at;
    time_t now;

    if (store == NULL || state == NULL || metadata_path == NULL ||
        session_id == NULL || value == NULL) {
        return OI_ERR_INVAL;
    }
    status = append_setting_record(store, state, field, value, value_len);
    if (status != OI_OK) {
        return status;
    }

    now = time(NULL);
    created_at = now == (time_t)-1 ? 0 : (int64_t)now;

    refresh_metadata(
        metadata_path, session_id,
        field == OI_CLI_HISTORY_SESSION_SETTING_MODEL
            ? value
            : state->last_model.data,
        field == OI_CLI_HISTORY_SESSION_SETTING_MODEL
            ? value_len
            : state->last_model.len,
        field == OI_CLI_HISTORY_SESSION_SETTING_CWD ? value
                                                     : state->last_cwd.data,
        field == OI_CLI_HISTORY_SESSION_SETTING_CWD ? value_len
                                                     : state->last_cwd.len,
        created_at, NULL);
    return OI_OK;
}
