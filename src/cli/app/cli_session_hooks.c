#include "cli/app/cli_session_hooks.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli/session/cli_session_metadata.h"
#include "cli/session/cli_session_metadata_store.h"

oi_status oi_cli_admin_list_sessions(void *user_data,
                                     struct oi_cli_session_list *out_list) {
    struct oi_cli_session_admin *context = user_data;
    return oi_cli_sessions_enumerate(context->root_override, out_list);
}

oi_status oi_cli_admin_list_trashed(void *user_data,
                                    struct oi_cli_session_list *out_list) {
    struct oi_cli_session_admin *context = user_data;
    return oi_cli_sessions_enumerate_trash(context->root_override, out_list);
}

oi_status oi_cli_admin_current_session(
    void *user_data, struct oi_cli_command_session_current *out_current) {
    struct oi_cli_session_admin *context = user_data;
    const char *id = oi_session_id(*context->session);

    out_current->id = id;
    out_current->path = context->persistence->session_path;
    out_current->healthy = 0;
    if (id == NULL || context->persistence->metadata_path == NULL) {
        return OI_OK;
    }
    {
        struct oi_cli_session_metadata metadata;
        oi_cli_session_metadata_init(&metadata);
        if (oi_cli_session_metadata_store_read(
                context->persistence->metadata_path, &metadata) == OI_OK &&
            metadata.session_id.len == strlen(id) &&
            memcmp(metadata.session_id.data, id, metadata.session_id.len) ==
                0) {
            out_current->healthy = 1;
        }
        oi_cli_session_metadata_free(&metadata);
    }
    return OI_OK;
}

oi_status oi_cli_admin_rename_session(void *user_data, const char *id,
                                      size_t id_len, const char *name,
                                      size_t name_len,
                                      char **out_error_detail) {
    struct oi_cli_session_admin *context = user_data;
    return oi_cli_session_rename(context->root_override, id, id_len, name,
                                 name_len, out_error_detail);
}

oi_status oi_cli_admin_trash_session(void *user_data, const char *id,
                                     size_t id_len, char **out_error_detail) {
    struct oi_cli_session_admin *context = user_data;
    return oi_cli_session_trash(context->root_override, id, id_len,
                                oi_session_id(*context->session),
                                out_error_detail);
}

oi_status oi_cli_admin_restore_session(void *user_data, const char *id,
                                       size_t id_len, char **out_error_detail) {
    struct oi_cli_session_admin *context = user_data;
    return oi_cli_session_restore_trashed(context->root_override, id, id_len,
                                          out_error_detail);
}

oi_status oi_cli_admin_delete_session(void *user_data, const char *id,
                                      size_t id_len, char **out_error_detail) {
    struct oi_cli_session_admin *context = user_data;
    return oi_cli_session_delete(context->root_override, id, id_len,
                                 out_error_detail);
}

oi_status oi_cli_admin_import_session(void *user_data, const char *path,
                                      size_t path_len, char **out_new_id,
                                      char **out_error_detail) {
    struct oi_cli_session_admin *context = user_data;
    return oi_cli_session_import(context->root_override, path, path_len,
                                 out_new_id, out_error_detail);
}

oi_status oi_cli_admin_switch_session(
    void *user_data, const char *id, size_t id_len,
    struct oi_cli_session_switch_result *out_result) {
    struct oi_cli_session_admin *context = user_data;
    oi_status status;

    status = oi_cli_session_switch(
        context->registry, context->root_override,
        oi_session_id(*context->session), id, id_len, context->default_model,
        context->default_cwd, stderr, out_result);
    if (status != OI_OK ||
        out_result->outcome != OI_CLI_SESSION_SWITCH_OK) {
        return status;
    }

    oi_session_destroy(context->registry, *context->session);
    oi_cli_history_store_free(context->store);
    oi_cli_history_replay_state_free(context->state);

    *context->store = out_result->store;
    oi_cli_history_store_init(&out_result->store);
    *context->state = out_result->state;
    oi_cli_history_replay_state_init(&out_result->state);
    *context->session = out_result->session;
    free(*context->switched_metadata_path);
    *context->switched_metadata_path = out_result->metadata_path;
    out_result->metadata_path = NULL;
    free(*context->switched_session_path);
    *context->switched_session_path = out_result->path;
    out_result->path = NULL;

    context->persistence->store = context->store;
    context->persistence->state = context->state;
    context->persistence->turn_id = context->state->next_turn_id;
    context->persistence->session_path = *context->switched_session_path;
    context->persistence->metadata_path = *context->switched_metadata_path;
    context->persistence->session_id = oi_session_id(*context->session);
    context->persistence->last_error = OI_OK;
    return oi_cli_string_set(&context->persistence->model,
                             out_result->model.data, out_result->model.len);
}

oi_status oi_cli_prepare_automatic_session(void *user_data,
                                           oi_arena **out_arena) {
    struct oi_cli_automatic_session *context = user_data;
    struct oi_cli_session_restore restore;
    oi_status status;

    if (context == NULL || context->registry == NULL ||
        context->session == NULL || context->location == NULL ||
        context->store == NULL || context->state == NULL ||
        context->persistence == NULL || context->pending_model == NULL ||
        context->pending_model->data == NULL ||
        context->default_cwd == NULL || out_arena == NULL ||
        *context->session != NULL) {
        return OI_ERR_INVAL;
    }
    status = oi_cli_session_location_create(context->root_override,
                                            context->location);
    if (status == OI_OK) {
        status = oi_session_create(
            context->registry, context->location->id,
            context->location->history_path, 0, context->session);
    }
    if (status == OI_OK) {
        status = oi_cli_history_store_load(
            oi_session_log(*context->session), context->store,
            context->state);
    }
    if (status == OI_OK && context->state->needs_transition) {
        struct oi_cli_history_record transition;

        oi_cli_history_record_init(&transition);
        status = oi_cli_history_record_set_transition(
            &transition, context->state->next_record_id,
            context->store->legacy_messages.len);
        if (status == OI_OK) {
            status = oi_cli_history_store_append(
                context->store, &transition, context->state);
        }
        oi_cli_history_record_free(&transition);
    }
    if (status != OI_OK) {
        return status;
    }

    oi_cli_session_restore_init(&restore);
    status = oi_cli_session_restore_settings(
        context->store, context->state, context->location->metadata_path,
        context->location->id, 1, NULL,
        context->pending_model->data, context->default_cwd,
        context->diagnostics, &restore);
    if (status == OI_OK) {
        status = oi_cli_string_set(context->pending_model, restore.model.data,
                                   restore.model.len);
    }
    if (status == OI_OK) {
        status = oi_cli_string_set(&context->persistence->model,
                                   restore.model.data, restore.model.len);
    }
    oi_cli_session_restore_free(&restore);
    if (status != OI_OK) {
        return status;
    }

    context->persistence->store = context->store;
    context->persistence->state = context->state;
    context->persistence->turn_id = context->state->next_turn_id;
    context->persistence->session_path = context->location->directory;
    context->persistence->metadata_path = context->location->metadata_path;
    context->persistence->session_id = context->location->id;
    context->persistence->last_error = OI_OK;
    *out_arena = oi_session_arena(*context->session);
    return *out_arena == NULL ? OI_ERR_IO : OI_OK;
}

const char *oi_cli_current_session_id(void *user_data) {
    oi_session *const *session = user_data;
    return session == NULL ? NULL : oi_session_id(*session);
}

static enum oi_cli_history_tool_outcome history_tool_outcome(
    enum oi_cli_conversation_tool_outcome outcome) {
    switch (outcome) {
    case OI_CLI_CONVERSATION_TOOL_COMPLETED:
    case OI_CLI_CONVERSATION_TOOL_FAILED:
        return OI_CLI_HISTORY_TOOL_COMPLETED;
    case OI_CLI_CONVERSATION_TOOL_DENIED:
        return OI_CLI_HISTORY_TOOL_NOT_EXECUTED;
    case OI_CLI_CONVERSATION_TOOL_OUTCOME_UNKNOWN:
        return OI_CLI_HISTORY_TOOL_OUTCOME_UNKNOWN;
    case OI_CLI_CONVERSATION_TOOL_NOT_EXECUTED:
        return OI_CLI_HISTORY_TOOL_NOT_EXECUTED;
    case OI_CLI_CONVERSATION_TOOL_NONE:
        return OI_CLI_HISTORY_TOOL_OUTCOME_NONE;
    }
    return OI_CLI_HISTORY_TOOL_OUTCOME_NONE;
}

oi_status oi_cli_persist_conversation_event(
    const struct oi_cli_conversation_event *event, void *user_data) {
    struct oi_cli_persistence *context = user_data;
    struct oi_cli_history_record record;
    oi_cli_history_record_init(&record);
    oi_status st = OI_OK;
    int append = 0;

    if (event->type == OI_CLI_CONVERSATION_EVENT_MESSAGE) {
        const struct oi_cli_message *message = event->as.message.value;
        const char *model =
            message->role == OI_CLI_MESSAGE_ASSISTANT
                ? event->as.message.model
                : NULL;
        size_t model_len =
            message->role == OI_CLI_MESSAGE_ASSISTANT
                ? event->as.message.model_len
                : 0;
        st = oi_cli_history_record_set_message(
            &record, context->state->next_record_id, context->turn_id,
            message,
            event->as.message.is_repair ? OI_CLI_HISTORY_MESSAGE_REPAIR
                                        : OI_CLI_HISTORY_MESSAGE_NORMAL,
            model, model_len,
            history_tool_outcome(event->as.message.tool_outcome),
            event->as.message.raw_tool_output,
            event->as.message.raw_tool_output_len,
            event->as.message.has_raw_tool_output);
        append = st == OI_OK;
    } else if (event->type ==
               OI_CLI_CONVERSATION_EVENT_TOOL_STARTING) {
        st = oi_cli_history_record_set_tool_started(
            &record, context->state->next_record_id, context->turn_id,
            event->as.tool_starting.id->data,
            event->as.tool_starting.id->len);
        append = st == OI_OK;
    } else if (event->type ==
               OI_CLI_CONVERSATION_EVENT_PARTIAL_ASSISTANT) {
        st = oi_cli_history_record_set_partial_assistant(
            &record, context->state->next_record_id, context->turn_id,
            event->as.bytes.data, event->as.bytes.len,
            context->model.data, context->model.len);
        append = st == OI_OK;
    }
    if (append) {
        st = oi_cli_history_store_append(context->store, &record,
                                         context->state);
    }
    oi_cli_history_record_free(&record);
    if (st != OI_OK) {
        context->last_error = st;
    }
    if (st == OI_OK &&
        event->type == OI_CLI_CONVERSATION_EVENT_TURN_DONE) {
        context->turn_id = context->state->next_turn_id;
    }
    return st;
}

oi_status oi_cli_persist_model_setting(void *user_data, const char *name,
                                       size_t name_len) {
    struct oi_cli_persistence *persistence = user_data;

    if (persistence->store == NULL) {
        return OI_OK;
    }
    return oi_cli_session_apply_setting(persistence->store, persistence->state,
                                        persistence->metadata_path,
                                        persistence->session_id,
                                        OI_CLI_HISTORY_SESSION_SETTING_MODEL,
                                        name, name_len);
}

oi_status oi_cli_persist_cwd_setting(void *user_data, const char *path,
                                     size_t path_len) {
    struct oi_cli_persistence *persistence = user_data;

    if (persistence->store == NULL) {
        return OI_OK;
    }
    return oi_cli_session_apply_setting(persistence->store, persistence->state,
                                        persistence->metadata_path,
                                        persistence->session_id,
                                        OI_CLI_HISTORY_SESSION_SETTING_CWD,
                                        path, path_len);
}

oi_status oi_cli_persist_queued_input(void *user_data, const char *content,
                                      size_t content_len,
                                      uint64_t *out_record_id) {
    struct oi_cli_persistence *persistence = user_data;
    struct oi_cli_history_record record;
    oi_status st;

    *out_record_id = 0;
    if (persistence->store == NULL) {
        return OI_OK;
    }
    oi_cli_history_record_init(&record);
    st = oi_cli_history_record_set_queued_input(
        &record, persistence->state->next_record_id,
        persistence->state->next_turn_id, content, content_len);
    if (st == OI_OK) {
        *out_record_id = persistence->state->next_record_id;
        st = oi_cli_history_store_append(persistence->store, &record,
                                         persistence->state);
    }
    oi_cli_history_record_free(&record);
    if (st != OI_OK) {
        persistence->last_error = st;
    }
    return st;
}

oi_status oi_cli_persist_queue_resolved(void *user_data,
                                        uint64_t queued_record_id,
                                        int consumed) {
    struct oi_cli_persistence *persistence = user_data;
    struct oi_cli_history_record record;
    oi_status st;

    if (persistence->store == NULL) {
        return OI_OK;
    }
    oi_cli_history_record_init(&record);
    st = oi_cli_history_record_set_queue_resolved(
        &record, persistence->state->next_record_id,
        persistence->state->pending_input_turn_id, queued_record_id,
        consumed ? OI_CLI_HISTORY_QUEUE_CONSUMED
                : OI_CLI_HISTORY_QUEUE_DISCARDED);
    if (st == OI_OK) {
        st = oi_cli_history_store_append(persistence->store, &record,
                                         persistence->state);
    }
    oi_cli_history_record_free(&record);
    if (st != OI_OK) {
        persistence->last_error = st;
    }
    return st;
}

oi_status oi_cli_persist_checkpoint(void *user_data,
                                    size_t prefix_message_count,
                                    const char *summary, size_t summary_len,
                                    const char *model, size_t model_len) {
    struct oi_cli_persistence *persistence = user_data;
    struct oi_cli_history_record record;
    oi_status st;

    if (persistence->store == NULL) {
        return OI_OK;
    }
    if (prefix_message_count == 0 ||
        prefix_message_count > persistence->state->context_len) {
        return OI_ERR_INVAL;
    }
    uint64_t first = persistence->state->context[0].record_id;
    uint64_t last =
        persistence->state->context[prefix_message_count - 1].record_id;

    oi_cli_history_record_init(&record);
    st = oi_cli_history_record_set_checkpoint(
        &record, persistence->state->next_record_id, summary, summary_len,
        model, model_len, first, last);
    if (st == OI_OK) {
        st = oi_cli_history_store_append(persistence->store, &record,
                                         persistence->state);
    }
    oi_cli_history_record_free(&record);
    if (st != OI_OK) {
        persistence->last_error = st;
    }
    return st;
}

oi_status oi_cli_seed_pending_draft_from_replay(
    struct oi_cli_history_store *store,
    struct oi_cli_history_replay_state *state,
    struct oi_cli_string *out_draft) {
    struct oi_cli_history_record record;
    oi_status st;

    if (!state->has_pending_input) {
        return OI_OK;
    }
    st = oi_cli_string_set(out_draft, state->pending_input.data,
                           state->pending_input.len);
    if (st != OI_OK) {
        return st;
    }
    oi_cli_history_record_init(&record);
    st = oi_cli_history_record_set_queue_resolved(
        &record, state->next_record_id, state->pending_input_turn_id,
        state->pending_input_record_id, OI_CLI_HISTORY_QUEUE_DISCARDED);
    if (st == OI_OK) {
        st = oi_cli_history_store_append(store, &record, state);
    }
    oi_cli_history_record_free(&record);
    if (st != OI_OK) {
        oi_cli_string_free(out_draft);
    }
    return st;
}

void oi_cli_persist_status_checkpoint(
    void *user_data, struct oi_cli_status_checkpoint *out_checkpoint) {
    const struct oi_cli_persistence *persistence = user_data;
    const struct oi_cli_history_replay_state *state = persistence->state;

    if (persistence->store == NULL || state == NULL ||
        !state->has_checkpoint) {
        return;
    }
    out_checkpoint->has_durable_checkpoint = 1;
    out_checkpoint->source_first_record_id =
        state->checkpoint_source_first_record_id;
    out_checkpoint->source_last_record_id =
        state->checkpoint_source_last_record_id;
}

int oi_cli_persistence_has_failed(void *user_data) {
    const struct oi_cli_persistence *persistence = user_data;
    return persistence->last_error != OI_OK;
}
