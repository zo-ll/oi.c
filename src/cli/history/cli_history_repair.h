#ifndef OI_CLI_HISTORY_REPAIR_H
#define OI_CLI_HISTORY_REPAIR_H

#include "cli/history/cli_history.h"
#include "cli/history/cli_history_replay.h"
#include "oi/status.h"

oi_status oi_cli_history_build_repairs(
    const struct oi_cli_history_replay_state *state,
    struct oi_cli_history *out_repairs);

#endif
