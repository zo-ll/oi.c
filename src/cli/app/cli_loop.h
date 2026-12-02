#ifndef OI_CLI_LOOP_H
#define OI_CLI_LOOP_H

#include <stddef.h>
#include <stdio.h>

#include "cli/turn/cli_conversation.h"
#include "cli/turn/cli_message.h"
#include "cli/tools/cli_tools.h"
#include "oi/arena.h"
#include "oi/llm.h"
#include "oi/reactor.h"
#include "oi/status.h"
#include "oi/tool.h"

struct oi_cli_loop_config {
    const char *model;
    int max_turns;
    int tool_timeout_ms;
    struct oi_cli_permission *permission;
    FILE *out;
    FILE *err;
    const struct oi_cli_message_list *initial_context;
    oi_cli_conversation_event_cb on_event;
    void *event_user_data;
    int print_usage;
    size_t tool_output_limit;
};

struct oi_cli_loop_result {
    char *assistant_text;
    size_t assistant_text_len;
};

oi_status oi_cli_loop_run(oi_llm_client *client, oi_reactor *reactor,
                          oi_arena *arena, oi_tool_registry *tools,
                          const struct oi_cli_loop_config *config,
                          const char *prompt,
                          struct oi_cli_loop_result *out_result);

#endif
