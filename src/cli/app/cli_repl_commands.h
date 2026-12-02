#ifndef OI_CLI_REPL_COMMANDS_H
#define OI_CLI_REPL_COMMANDS_H

#include <stddef.h>

#include "cli/app/cli_repl.h"
#include "cli/tui/cli_composer.h"
#include "cli/tui/cli_input_history.h"

struct oi_cli_repl_switch_outcome {
    int terminate;
    int switched;
    enum oi_cli_session_model_origin model_origin;
};

oi_status oi_cli_repl_seed_input_history(
    struct oi_cli_input_history *history,
    const struct oi_cli_message_list *messages);

oi_status oi_cli_repl_session_switch(
    const struct oi_cli_repl_config *config,
    struct oi_cli_composer *composer, int signal_fd, oi_llm_client *client,
    oi_reactor *reactor, oi_tool_registry *tools,
    struct oi_cli_conversation_config *conversation_config,
    struct oi_cli_string *current_model,
    struct oi_cli_input_history *input_history, const char *rest,
    size_t rest_len, oi_cli_conversation **conversation,
    oi_arena **active_arena, struct oi_cli_message_list *switched_context,
    int *has_switched_context, struct oi_cli_repl_switch_outcome *out_outcome);

oi_status oi_cli_repl_session_delete(const struct oi_cli_repl_config *config,
                                     struct oi_cli_composer *composer,
                                     int signal_fd, const char *rest,
                                     size_t rest_len);

oi_status oi_cli_repl_session_import(const struct oi_cli_repl_config *config,
                                     struct oi_cli_composer *composer,
                                     int signal_fd, const char *rest,
                                     size_t rest_len);

oi_status oi_cli_repl_compact(
    const struct oi_cli_repl_config *config, struct oi_cli_composer *composer,
    int signal_fd, oi_llm_client *client, oi_reactor *reactor,
    oi_cli_conversation *conversation,
    const struct oi_cli_string *current_model, const char *arguments,
    size_t arguments_len, unsigned int *checkpoints_applied,
    int *out_terminate);

#endif
