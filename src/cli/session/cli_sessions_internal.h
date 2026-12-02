#ifndef OI_CLI_SESSIONS_INTERNAL_H
#define OI_CLI_SESSIONS_INTERNAL_H

#include <stddef.h>

#include "cli/session/cli_session_metadata.h"
#include "cli/session/cli_sessions.h"
#include "oi/status.h"

oi_status oi_cli_sessions_join_path(const char *left, const char *right,
                                    char **out_path);
oi_status oi_cli_sessions_ensure_directory(const char *path);
oi_status oi_cli_sessions_trash_root(const char *root_override,
                                     char **out_trash_root);

int oi_cli_session_lock_metadata(const char *metadata_path);
void oi_cli_session_unlock_metadata(int fd);
enum oi_cli_session_lock_state oi_cli_session_probe_lock(
    const char *history_path);
oi_status oi_cli_session_load_metadata(
    const char *directory, const char *id, size_t id_len,
    struct oi_cli_session_metadata *out_metadata);

#endif
