#include "cli/app/cli_repl_commands.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli/command/cli_commands.h"
#include "cli/turn/cli_compact.h"

oi_status oi_cli_repl_seed_input_history(
    struct oi_cli_input_history *history,
    const struct oi_cli_message_list *messages) {
    size_t i;

    if (messages == NULL) {
        return OI_OK;
    }
    for (i = 0; i < messages->len; i++) {
        const struct oi_cli_message *message = &messages->items[i];
        oi_status status;

        if (message->role != OI_CLI_MESSAGE_USER ||
            message->content.len == 0) {
            continue;
        }
        status = oi_cli_input_history_append(
            history, message->content.data, message->content.len);
        if (status != OI_OK) {
            return status;
        }
    }
    return OI_OK;
}

static oi_status repl_confirm(struct oi_cli_composer *composer, int signal_fd,
                              const char *cancel_text,
                              const char *proceed_text, int *out_confirmed,
                              int *out_terminate) {
    struct oi_cli_render_line options[2];
    size_t selected = 0;
    int cancelled = 0;
    oi_status status;

    options[0].text = cancel_text;
    options[0].len = strlen(cancel_text);
    options[1].text = proceed_text;
    options[1].len = strlen(proceed_text);
    *out_confirmed = 0;
    *out_terminate = 0;

    status = oi_cli_composer_select(composer, signal_fd, NULL, 0, options, 2,
                                    0, &selected, &cancelled, out_terminate);
    if (status != OI_OK || *out_terminate != 0) {
        return status;
    }
    status = oi_cli_composer_redraw(composer);
    if (status != OI_OK) {
        return status;
    }
    *out_confirmed = !cancelled && selected == 1;
    return OI_OK;
}

static oi_status repl_confirmation_text(
    const char *prefix, const char *target, size_t target_len,
    const char *suffix, char **out_text) {
    size_t prefix_len = strlen(prefix);
    size_t suffix_len = strlen(suffix);
    char *text;

    if (prefix_len > SIZE_MAX - suffix_len - 1 ||
        target_len > SIZE_MAX - prefix_len - suffix_len - 1) {
        return OI_ERR_NOMEM;
    }
    text = malloc(prefix_len + target_len + suffix_len + 1);
    if (text == NULL) {
        return OI_ERR_NOMEM;
    }
    memcpy(text, prefix, prefix_len);
    memcpy(text + prefix_len, target, target_len);
    memcpy(text + prefix_len + target_len, suffix, suffix_len);
    text[prefix_len + target_len + suffix_len] = '\0';
    *out_text = text;
    return OI_OK;
}

static oi_status repl_print_replay(FILE *out,
                                   const struct oi_cli_message_list *context) {
    size_t index;

    for (index = 0; index < context->len; index++) {
        const struct oi_cli_message *message = &context->items[index];
        const char *role;

        switch (message->role) {
        case OI_CLI_MESSAGE_USER:
            role = "you";
            break;
        case OI_CLI_MESSAGE_ASSISTANT:
            role = "oi";
            break;
        case OI_CLI_MESSAGE_TOOL:
            role = "tool";
            break;
        default:
            role = "?";
            break;
        }
        if (message->content.len > 0) {
            if (message->role == OI_CLI_MESSAGE_TOOL) {
                if (fprintf(out, "%s [%.*s]: %.*s\n", role,
                            (int)message->tool_call_id.len,
                            message->tool_call_id.data,
                            (int)message->content.len,
                            message->content.data) < 0) {
                    return OI_ERR_IO;
                }
            } else if (fprintf(out, "%s: %.*s\n", role,
                               (int)message->content.len,
                               message->content.data) < 0) {
                return OI_ERR_IO;
            }
        }
        for (size_t call_index = 0;
             call_index < message->tool_calls_len; call_index++) {
            const struct oi_cli_tool_call_value *call =
                &message->tool_calls[call_index];

            if (fprintf(out,
                        "%s tool call:\n"
                        "  id: %.*s\n"
                        "  name: %.*s\n"
                        "  arguments: %.*s\n",
                        role, (int)call->id.len, call->id.data,
                        (int)call->name.len, call->name.data,
                        (int)call->arguments.len,
                        call->arguments.data) < 0) {
                return OI_ERR_IO;
            }
        }
    }
    return fflush(out) != 0 ? OI_ERR_IO : OI_OK;
}

static const char *repl_switch_outcome_text(
    enum oi_cli_session_switch_outcome outcome) {
    switch (outcome) {
    case OI_CLI_SESSION_SWITCH_SAME:
        return "already on that session";
    case OI_CLI_SESSION_SWITCH_NOT_FOUND:
        return "no such session";
    case OI_CLI_SESSION_SWITCH_BUSY:
        return "session is open in another process";
    case OI_CLI_SESSION_SWITCH_INVALID:
        return "invalid session id";
    case OI_CLI_SESSION_SWITCH_CORRUPT:
        return "session could not be loaded";
    case OI_CLI_SESSION_SWITCH_OK:
    default:
        return "switched";
    }
}

oi_status oi_cli_repl_session_switch(
    const struct oi_cli_repl_config *config,
    struct oi_cli_composer *composer, int signal_fd, oi_llm_client *client,
    oi_reactor *reactor, oi_tool_registry *tools,
    struct oi_cli_conversation_config *conversation_config,
    struct oi_cli_string *current_model,
    struct oi_cli_input_history *input_history, const char *rest,
    size_t rest_len, oi_cli_conversation **conversation,
    oi_arena **active_arena, struct oi_cli_message_list *switched_context,
    int *has_switched_context,
    struct oi_cli_repl_switch_outcome *out_outcome) {
    struct oi_cli_session_switch_result result;
    struct oi_cli_message_list rollback_context;
    const char *id;
    const char *extra;
    size_t id_len;
    size_t extra_len;
    int had_conversation;
    oi_status status;

    out_outcome->terminate = 0;
    out_outcome->switched = 0;
    out_outcome->model_origin = OI_CLI_SESSION_MODEL_UNKNOWN;
    oi_cli_command_split_first_token(rest, rest_len, &id, &id_len, &extra,
                                     &extra_len);
    if (id_len == 0 || extra_len != 0) {
        return fputs("oi: usage: /session switch ID\n", config->err) == EOF ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }
    if (config->switch_session == NULL) {
        return fputs("oi: /session switch is not available in this context\n",
                     config->err) == EOF ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }

    had_conversation = *conversation != NULL;
    oi_cli_message_list_init(&rollback_context);
    if (had_conversation) {
        const struct oi_cli_message_list *live =
            oi_cli_conversation_messages(*conversation);
        size_t index;

        for (index = 0; live != NULL && index < live->len; index++) {
            status = oi_cli_message_list_append_clone(&rollback_context,
                                                      &live->items[index]);
            if (status != OI_OK) {
                oi_cli_message_list_free(&rollback_context);
                return status;
            }
        }
        oi_cli_conversation_destroy(*conversation);
        *conversation = NULL;
    }

    oi_cli_session_switch_result_init(&result);
    status = config->switch_session(config->switch_session_user_data, id,
                                    id_len, &result);
    if (status != OI_OK) {
        oi_cli_session_switch_result_free(&result);
        oi_cli_message_list_free(&rollback_context);
        return status;
    }

    if (result.outcome != OI_CLI_SESSION_SWITCH_OK) {
        oi_status message_status = OI_OK;
        if (fprintf(config->err, "oi: %.*s: %s\n", (int)id_len, id,
                    repl_switch_outcome_text(result.outcome)) < 0 ||
            fflush(config->err) != 0) {
            message_status = OI_ERR_IO;
        }
        oi_cli_session_switch_result_free(&result);
        status = OI_OK;
        if (had_conversation) {
            conversation_config->model = current_model->data;
            status = oi_cli_conversation_create(
                client, reactor, *active_arena, tools, conversation_config,
                &rollback_context, conversation);
        }
        oi_cli_message_list_free(&rollback_context);
        return status != OI_OK ? status : message_status;
    }

    oi_cli_message_list_free(&rollback_context);
    size_t damaged = oi_sesslog_damaged_bytes(oi_session_log(result.session));
    if (damaged > 0) {
        (void)fprintf(config->err,
                      "oi: %.*s: session log was damaged: removed %zu bytes; "
                      "the original file is kept next to it with a .corrupt "
                      "suffix\n",
                      (int)id_len, id, damaged);
    }
    *active_arena = oi_session_arena(result.session);
    status = oi_cli_string_set(current_model, result.model.data,
                               result.model.len);
    if (status == OI_OK) {
        out_outcome->switched = 1;
        out_outcome->model_origin = result.model_origin;
        oi_cli_message_list_free(switched_context);
        *switched_context = result.initial_context;
        result.initial_context = (struct oi_cli_message_list){0};
        *has_switched_context = 1;
        oi_cli_input_history_free(input_history);
        oi_cli_input_history_init(input_history);
        status = oi_cli_repl_seed_input_history(input_history,
                                                switched_context);
    }
    if (status == OI_OK) {
        conversation_config->model = current_model->data;
        status = oi_cli_conversation_create(client, reactor, *active_arena,
                                            tools, conversation_config,
                                            switched_context, conversation);
    }
    if (status != OI_OK) {
        oi_cli_session_switch_result_free(&result);
        return status;
    }
    if (fprintf(config->out, "oi: switched to session %.*s\n", (int)id_len,
                id) < 0 ||
        fflush(config->out) != 0) {
        oi_cli_session_switch_result_free(&result);
        return OI_ERR_IO;
    }

    if (switched_context->len > 0) {
        int confirmed = 0;
        int terminate = 0;

        status = repl_confirm(composer, signal_fd, "Continue without replay",
                              "Show the restored conversation", &confirmed,
                              &terminate);
        if (status != OI_OK || terminate) {
            out_outcome->terminate = terminate;
            oi_cli_session_switch_result_free(&result);
            return status;
        }
        if (confirmed) {
            status = repl_print_replay(config->out, switched_context);
            if (status != OI_OK) {
                oi_cli_session_switch_result_free(&result);
                return status;
            }
        }
    }
    oi_cli_session_switch_result_free(&result);
    return OI_OK;
}

oi_status oi_cli_repl_session_delete(
    const struct oi_cli_repl_config *config,
    struct oi_cli_composer *composer, int signal_fd, const char *rest,
    size_t rest_len) {
    const char *id;
    const char *extra;
    size_t id_len;
    size_t extra_len;
    char *detail = NULL;
    char *confirmation = NULL;
    int confirmed = 0;
    int terminate = 0;
    oi_status status;

    oi_cli_command_split_first_token(rest, rest_len, &id, &id_len, &extra,
                                     &extra_len);
    if (id_len == 0 || extra_len != 0) {
        return fputs("oi: usage: /session delete ID\n", config->err) == EOF ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }
    if (config->delete_session == NULL) {
        return fputs("oi: /session delete is not available in this context\n",
                     config->err) == EOF ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }
    status = repl_confirmation_text(
        "Permanently delete session ", id, id_len, " (cannot be undone)",
        &confirmation);
    if (status == OI_OK) {
        status = repl_confirm(composer, signal_fd, "Cancel", confirmation,
                              &confirmed, &terminate);
    }
    free(confirmation);
    if (status != OI_OK || terminate) {
        return status;
    }
    if (!confirmed) {
        return fputs("oi: deletion cancelled\n", config->err) == EOF ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }
    status = config->delete_session(config->delete_session_user_data, id,
                                    id_len, &detail);
    if (status == OI_OK) {
        if (fprintf(config->out, "oi: deleted session %.*s\n", (int)id_len,
                    id) < 0 ||
            fflush(config->out) != 0) {
            free(detail);
            return OI_ERR_IO;
        }
    } else if (fprintf(config->err, "oi: %.*s: %s\n", (int)id_len, id,
                       detail != NULL ? detail : "could not delete") < 0 ||
               fflush(config->err) != 0) {
        free(detail);
        return OI_ERR_IO;
    }
    free(detail);
    return OI_OK;
}

oi_status oi_cli_repl_session_import(
    const struct oi_cli_repl_config *config,
    struct oi_cli_composer *composer, int signal_fd, const char *rest,
    size_t rest_len) {
    char *new_id = NULL;
    char *detail = NULL;
    char *confirmation = NULL;
    int confirmed = 0;
    int terminate = 0;
    oi_status status;

    if (rest_len == 0) {
        return fputs("oi: usage: /session import PATH\n", config->err) ==
                           EOF ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }
    if (config->import_session == NULL) {
        return fputs("oi: /session import is not available in this context\n",
                     config->err) == EOF ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }
    status = repl_confirmation_text("Copy '", rest, rest_len,
                                    "' into a new session", &confirmation);
    if (status == OI_OK) {
        status = repl_confirm(composer, signal_fd, "Cancel", confirmation,
                              &confirmed, &terminate);
    }
    free(confirmation);
    if (status != OI_OK || terminate) {
        return status;
    }
    if (!confirmed) {
        return fputs("oi: import cancelled\n", config->err) == EOF ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }
    status = config->import_session(config->import_session_user_data, rest,
                                    rest_len, &new_id, &detail);
    if (status == OI_OK) {
        if (fprintf(config->out,
                    "oi: imported as session %s (use /session switch %s to "
                    "open it)\n",
                    new_id, new_id) < 0 ||
            fflush(config->out) != 0) {
            free(new_id);
            free(detail);
            return OI_ERR_IO;
        }
    } else if (fprintf(config->err, "oi: import failed: %s\n",
                       detail != NULL ? detail : "could not import") < 0 ||
               fflush(config->err) != 0) {
        free(new_id);
        free(detail);
        return OI_ERR_IO;
    }
    free(new_id);
    free(detail);
    return OI_OK;
}

static oi_status repl_print_error(const struct oi_cli_repl_config *config,
                                  const char *text) {
    return fputs(text, config->err) == EOF || fflush(config->err) != 0
               ? OI_ERR_IO
               : OI_OK;
}

oi_status oi_cli_repl_compact(
    const struct oi_cli_repl_config *config, struct oi_cli_composer *composer,
    int signal_fd, oi_llm_client *client, oi_reactor *reactor,
    oi_cli_conversation *conversation,
    const struct oi_cli_string *current_model, const char *arguments,
    size_t arguments_len, unsigned int *checkpoints_applied,
    int *out_terminate) {
    size_t keep_turns = 8;
    size_t turns_value = 0;
    int has_value = 0;
    size_t prefix_count = 0;
    size_t total_turns = 0;
    oi_json_writer *writer = NULL;
    struct oi_cli_compact_result result;
    int result_ready = 0;
    oi_status status;

    *out_terminate = 0;
    if (oi_cli_compact_parse_turns(arguments, arguments_len, &turns_value,
                                   &has_value) != OI_OK) {
        return repl_print_error(config, "oi: usage: /compact [turns]\n");
    }
    if (has_value) {
        keep_turns = turns_value;
    }
    if (conversation == NULL) {
        return repl_print_error(config, "oi: nothing to compact yet\n");
    }

    const struct oi_cli_message_list *messages =
        oi_cli_conversation_messages(conversation);
    status = oi_cli_compact_select_prefix(messages, keep_turns, &prefix_count,
                                          &total_turns);
    if (status != OI_OK) {
        return status;
    }
    if (prefix_count == 0) {
        return fprintf(config->err,
                       "oi: nothing to compact (%zu turn%s, keeping %zu)\n",
                       total_turns, total_turns == 1 ? "" : "s",
                       keep_turns) < 0 ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }

    status = oi_cli_compact_build_request(messages, prefix_count,
                                          current_model->data,
                                          current_model->len, &writer);
    if (status != OI_OK) {
        return status;
    }
    size_t body_len = 0;
    const char *body = oi_json_writer_data(writer, &body_len);
    status = oi_cli_terminal_set_isig(&composer->terminal, 1);
    if (status == OI_OK) {
        status = oi_cli_compact_run(client, reactor,
                                    oi_cli_conversation_arena(conversation),
                                    signal_fd, body, body_len, &result);
        result_ready = status == OI_OK;
        oi_status restore_status =
            oi_cli_terminal_set_isig(&composer->terminal, 0);
        if (status == OI_OK && restore_status != OI_OK) {
            status = restore_status;
        }
    }
    oi_json_writer_destroy(writer);
    if (status != OI_OK) {
        if (result_ready) {
            oi_cli_compact_result_free(&result);
        }
        return status;
    }

    if (result.outcome == OI_CLI_COMPACT_CANCELLED) {
        *out_terminate = result.terminate_signal != 0;
        oi_cli_compact_result_free(&result);
        return *out_terminate
                   ? OI_OK
                   : repl_print_error(config, "oi: compaction cancelled\n");
    }
    if (result.outcome == OI_CLI_COMPACT_FAILED) {
        oi_status failed_status = result.status;
        oi_cli_compact_result_free(&result);
        return fprintf(config->err, "oi: compaction failed: %s\n",
                       oi_status_str(failed_status)) < 0 ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }

    if (config->persist_checkpoint != NULL) {
        status = config->persist_checkpoint(
            config->persist_checkpoint_user_data, prefix_count,
            result.summary, result.summary_len, current_model->data,
            current_model->len);
    }
    if (status != OI_OK) {
        oi_cli_compact_result_free(&result);
        if (config->is_durably_failed != NULL &&
            config->is_durably_failed(config->is_durably_failed_user_data)) {
            return status;
        }
        return fprintf(config->err, "oi: turn failed: %s\n",
                       oi_status_str(status)) < 0 ||
                       fflush(config->err) != 0
                   ? OI_ERR_IO
                   : OI_OK;
    }
    status = oi_cli_conversation_apply_checkpoint_take_summary(
        conversation, prefix_count, &result.summary, result.summary_len);
    size_t compacted_turns = total_turns - keep_turns;
    oi_cli_compact_result_free(&result);
    if (status != OI_OK) {
        return status;
    }
    (*checkpoints_applied)++;
    return fprintf(config->out,
                   "oi: compacted %zu turn%s into a checkpoint "
                   "(kept last %zu)\n",
                   compacted_turns, compacted_turns == 1 ? "" : "s",
                   keep_turns) < 0 ||
                   fflush(config->out) != 0
               ? OI_ERR_IO
               : OI_OK;
}
