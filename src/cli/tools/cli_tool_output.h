#ifndef OI_CLI_TOOL_OUTPUT_H
#define OI_CLI_TOOL_OUTPUT_H

#include <stddef.h>

#include "cli/text/cli_bytebuf.h"
#include "oi/status.h"

oi_status oi_cli_tool_output_bound(const char *text, size_t len,
                                   size_t limit, const char *directory,
                                   struct oi_cli_bytebuf *out_bounded);

#endif
