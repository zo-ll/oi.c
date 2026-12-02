#ifndef OI_CLI_SESSION_HOOKS_H
#define OI_CLI_SESSION_HOOKS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "cli/app/cli_repl.h"
#include "cli/history/cli_history_store.h"
#include "cli/session/cli_sessions.h"
#include "oi/session.h"

struct oi_cli_persistence {
    struct oi_cli_history_store *store;
    struct oi_cli_history_replay_state *state;
    uint64_t turn_id;
    struct oi_cli_string model;
    const char *session_path;
    const char *metadata_path;
    const char *session_id;
    oi_status last_error;
};

struct oi_cli_automatic_session {
    oi_session_registry *registry;
    oi_session **session;
    const char *root_override;
    struct oi_cli_session_location *location;
    struct oi_cli_history_store *store;
    struct oi_cli_history_replay_state *state;
    struct oi_cli_persistence *persistence;
    struct oi_cli_string *pending_model;
    const char *default_cwd;
    FILE *diagnostics;
};

struct oi_cli_session_admin {
    oi_session_registry *registry;
    oi_session **session;
    const char *root_override;
    const char *default_model;
    const char *default_cwd;
    struct oi_cli_history_store *store;
    struct oi_cli_history_replay_state *state;
    struct oi_cli_persistence *persistence;
    char **switched_metadata_path;
    char **switched_session_path;
};

oi_status oi_cli_admin_list_sessions(void *user_data,
                                     struct oi_cli_session_list *out_list);

oi_status oi_cli_admin_list_trashed(void *user_data,
                                    struct oi_cli_session_list *out_list);

oi_status oi_cli_admin_current_session(
    void *user_data, struct oi_cli_command_session_current *out_current);

oi_status oi_cli_admin_rename_session(void *user_data, const char *id,
                                      size_t id_len, const char *name,
                                      size_t name_len, char **out_error_detail);

oi_status oi_cli_admin_trash_session(void *user_data, const char *id,
                                     size_t id_len, char **out_error_detail);

oi_status oi_cli_admin_restore_session(void *user_data, const char *id,
                                       size_t id_len, char **out_error_detail);

oi_status oi_cli_admin_delete_session(void *user_data, const char *id,
                                      size_t id_len, char **out_error_detail);

oi_status oi_cli_admin_import_session(void *user_data, const char *path,
                                      size_t path_len, char **out_new_id,
                                      char **out_error_detail);

oi_status oi_cli_admin_switch_session(
    void *user_data, const char *id, size_t id_len,
    struct oi_cli_session_switch_result *out_result);

oi_status oi_cli_prepare_automatic_session(void *user_data,
                                           oi_arena **out_arena);

const char *oi_cli_current_session_id(void *user_data);

oi_status oi_cli_persist_conversation_event(
    const struct oi_cli_conversation_event *event, void *user_data);

oi_status oi_cli_persist_model_setting(void *user_data, const char *name,
                                       size_t name_len);

oi_status oi_cli_persist_cwd_setting(void *user_data, const char *path,
                                     size_t path_len);

oi_status oi_cli_persist_queued_input(void *user_data, const char *content,
                                      size_t content_len,
                                      uint64_t *out_record_id);

oi_status oi_cli_persist_queue_resolved(void *user_data,
                                        uint64_t queued_record_id,
                                        int consumed);

oi_status oi_cli_persist_checkpoint(void *user_data,
                                    size_t prefix_message_count,
                                    const char *summary, size_t summary_len,
                                    const char *model, size_t model_len);

oi_status oi_cli_seed_pending_draft_from_replay(
    struct oi_cli_history_store *store,
    struct oi_cli_history_replay_state *state, struct oi_cli_string *out_draft);

void oi_cli_persist_status_checkpoint(
    void *user_data, struct oi_cli_status_checkpoint *out_checkpoint);

int oi_cli_persistence_has_failed(void *user_data);

#endif
