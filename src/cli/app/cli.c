#define _GNU_SOURCE

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lib/compat.h"
#include "cli/app/cli_loop.h"
#include "cli/app/cli_repl.h"
#include "cli/app/cli_session_hooks.h"
#include "cli/session/cli_sessions.h"
#include "cli/history/cli_history_repair.h"
#include "cli/history/cli_history_store.h"
#include "cli/auth/cli_credentials.h"
#include "cli/session/cli_session_metadata.h"
#include "cli/tools/cli_tool_run.h"
#include "cli/tools/cli_tools.h"
#include "oi/config.h"
#include "oi/json.h"
#include "oi/llm.h"
#include "oi/reactor.h"
#include "oi/session.h"

static void remove_tool_output_dir(const char *directory) {
    DIR *entries;
    struct dirent *entry;
    char path[PATH_MAX];

    if (directory[0] == '\0' || (entries = opendir(directory)) == NULL) {
        return;
    }
    while ((entry = readdir(entries)) != NULL) {
        if (strcmp(entry->d_name, ".") != 0 &&
            strcmp(entry->d_name, "..") != 0 &&
            snprintf(path, sizeof path, "%s/%s", directory, entry->d_name) <
                (int)sizeof path) {
            unlink(path);
        }
    }
    closedir(entries);
    rmdir(directory);
}

static void print_usage(void) {
    printf(
        "usage: oi [flags] [\"prompt\"]\n"
        "\n"
        "Runs an interactive chat on a terminal, or one model turn when given\n"
        "a prompt argument or redirected stdin.\n"
        "\n"
        "A terminal session is durable; a one-shot run is ephemeral unless\n"
        "--session is given.\n"
        "\n"
        "flags:\n"
        "  --config PATH        config file to load (may not hold the key)\n"
        "  --session ID         durable session log <session-dir>/<ID>.oilog\n"
        "  --session-dir DIR    session storage root (default: \".\" with\n"
        "                       --session, else $XDG_STATE_HOME/oi/sessions)\n"
        "  --host HOST          API host (default: api.openai.com)\n"
        "  --port PORT          API port (default: 443)\n"
        "  --path PATH          API path (default: /v1/chat/completions)\n"
        "  --model MODEL        model name\n"
        "  --api-key KEY        API key (or set OI_API_KEY)\n"
        "  --ca-file PATH       custom CA bundle for TLS verification\n"
        "  --timeout-ms MS      end-to-end request timeout\n"
        "  --max-turns N        maximum model turns (default: 8)\n"
        "  --allow-tools        run requested tools without prompting\n"
        "  --deny-tools         reject every requested tool\n"
        "                       (default: ask on a terminal, refuse otherwise)\n"
        "  --tool-output-limit BYTES\n"
        "                       tool output bytes sent to the model "
        "(default: 12288,\n"
        "                       0: no limit)\n"
        "  --usage              print token usage to stderr after a one-shot "
        "run\n"
        "  --tls / --no-tls     use TLS (default: on)\n"
        "  --dry-run            resolve config and print the request, don't send it\n"
        "  -h, --help           show this help\n"
        "\n"
        "Interactive commands and key bindings: /help.\n"
        "Full guide, including session storage:\n"
        "https://github.com/zo-ll/oi.c/blob/main/docs/CLI.md\n");
}

static const char *config_flag_key(const char *arg) {
    static const struct {
        const char *flag;
        const char *key;
    } table[] = {
        {"--host", "host"},       {"--port", "port"},
        {"--ca-file", "ca_file"}, {"--path", "path"},
        {"--model", "model"},     {"--timeout-ms", "timeout_ms"},
        {"--api-key", "api_key"},
    };
    for (size_t i = 0; i < sizeof table / sizeof table[0]; i++) {
        if (strcmp(arg, table[i].flag) == 0) {
            return table[i].key;
        }
    }
    return NULL;
}

struct strbuf {
    char *data;
    size_t len;
    size_t cap;
};

static int strbuf_append(struct strbuf *b, const char *data, size_t len) {
    if (len > (size_t)-1 - b->len - 1) {
        return -1;
    }
    size_t needed = b->len + len + 1;
    if (needed > b->cap) {
        size_t new_cap = b->cap == 0 ? 256 : b->cap;
        while (new_cap < needed) {
            if (new_cap > (size_t)-1 / 2) {
                return -1;
            }
            new_cap *= 2;
        }
        char *nb = realloc(b->data, new_cap);
        if (nb == NULL) {
            return -1;
        }
        b->data = nb;
        b->cap = new_cap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = '\0';
    return 0;
}

static char *read_stdin_all(oi_status *out_status) {
    struct strbuf b = {0};
    if (strbuf_append(&b, "", 0) != 0) {
        *out_status = OI_ERR_NOMEM;
        return NULL;
    }
    char chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof chunk, stdin)) > 0) {
        if (strbuf_append(&b, chunk, n) != 0) {
            free(b.data);
            *out_status = OI_ERR_NOMEM;
            return NULL;
        }
    }
    if (ferror(stdin)) {
        free(b.data);
        *out_status = OI_ERR_IO;
        return NULL;
    }
    if (b.len > 0 && b.data[b.len - 1] == '\n') {
        b.data[--b.len] = '\0';
    }
    *out_status = OI_OK;
    return b.data;
}

static oi_status build_request_body(const char *model, const char *prompt,
                                     oi_json_writer **out_writer) {
    oi_json_writer *w = oi_json_writer_create();
    if (w == NULL) {
        return OI_ERR_NOMEM;
    }

    oi_status st;
#define WRITE_JSON(expr)          \
    do {                          \
        st = (expr);              \
        if (st != OI_OK) {        \
            goto fail;            \
        }                         \
    } while (0)
    WRITE_JSON(oi_json_write_object_begin(w));
    WRITE_JSON(oi_json_write_object_key(w, "model", 5));
    WRITE_JSON(oi_json_write_string(w, model, strlen(model)));
    WRITE_JSON(oi_json_write_object_key(w, "stream", 6));
    WRITE_JSON(oi_json_write_bool(w, 1));
    WRITE_JSON(oi_json_write_object_key(w, "messages", 8));
    WRITE_JSON(oi_json_write_array_begin(w));
    WRITE_JSON(oi_json_write_object_begin(w));
    WRITE_JSON(oi_json_write_object_key(w, "role", 4));
    WRITE_JSON(oi_json_write_string(w, "user", 4));
    WRITE_JSON(oi_json_write_object_key(w, "content", 7));
    WRITE_JSON(oi_json_write_string(w, prompt, strlen(prompt)));
    WRITE_JSON(oi_json_write_object_end(w));
    WRITE_JSON(oi_json_write_array_end(w));
    WRITE_JSON(oi_json_write_object_end(w));
#undef WRITE_JSON

    *out_writer = w;
    return OI_OK;

fail:
#undef WRITE_JSON
    oi_json_writer_destroy(w);
    return st;
}


int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "--run-tool") == 0) {
        return oi_cli_tool_main(argv[2]);
    }

    const char *config_path = NULL;
    const char *session_id = NULL;
    const char *session_dir = ".";
    int session_dir_set = 0;
    const char *prompt = NULL;
    int cli_use_tls = -1;
    int dry_run = 0;
    int max_turns = 8;
    int report_usage = 0;
    long tool_output_limit = 12288;
    char tool_output_dir[PATH_MAX] = "";
    oi_cli_tool_policy tool_policy = OI_CLI_TOOLS_ASK;

    struct {
        const char *key;
        const char *value;
    } overrides[32];
    size_t n_overrides = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_usage();
            return 0;
        }
        if (strcmp(arg, "--dry-run") == 0) {
            dry_run = 1;
            continue;
        }
        if (strcmp(arg, "--usage") == 0) {
            report_usage = 1;
            continue;
        }
        if (strcmp(arg, "--allow-tools") == 0) {
            tool_policy = OI_CLI_TOOLS_ALLOW;
            continue;
        }
        if (strcmp(arg, "--deny-tools") == 0) {
            tool_policy = OI_CLI_TOOLS_DENY;
            continue;
        }
        if (strcmp(arg, "--tool-output-limit") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "oi: --tool-output-limit requires a value\n");
                return 1;
            }
            char *end = NULL;
            long value = strtol(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0' || value < 0 ||
                value > 1024 * 1024) {
                fprintf(stderr, "oi: invalid --tool-output-limit value: %s\n",
                        argv[i]);
                return 1;
            }
            tool_output_limit = value;
            continue;
        }
        if (strcmp(arg, "--max-turns") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "oi: --max-turns requires a value\n");
                return 1;
            }
            char *end = NULL;
            long value = strtol(argv[i], &end, 10);
            if (end == argv[i] || *end != '\0' || value <= 0 ||
                value > 1000) {
                fprintf(stderr, "oi: invalid --max-turns value: %s\n",
                        argv[i]);
                return 1;
            }
            max_turns = (int)value;
            continue;
        }
        if (strcmp(arg, "--tls") == 0) {
            cli_use_tls = 1;
            continue;
        }
        if (strcmp(arg, "--no-tls") == 0) {
            cli_use_tls = 0;
            continue;
        }
        if (strcmp(arg, "--config") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "oi: --config requires a value\n");
                return 1;
            }
            config_path = argv[i];
            continue;
        }
        if (strcmp(arg, "--session") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "oi: --session requires a value\n");
                return 1;
            }
            session_id = argv[i];
            if (!oi_cli_session_id_is_safe(session_id, strlen(session_id))) {
                fprintf(stderr,
                        "oi: invalid session ID '%s' (use letters, digits, "
                        "'_' and '-')\n",
                        session_id);
                return 1;
            }
            continue;
        }
        if (strcmp(arg, "--session-dir") == 0) {
            if (++i >= argc) {
                fprintf(stderr, "oi: --session-dir requires a value\n");
                return 1;
            }
            session_dir = argv[i];
            session_dir_set = 1;
            continue;
        }

        const char *key = config_flag_key(arg);
        if (key != NULL) {
            if (++i >= argc) {
                fprintf(stderr, "oi: %s requires a value\n", arg);
                return 1;
            }
            if (n_overrides >= sizeof overrides / sizeof overrides[0]) {
                fprintf(stderr, "oi: too many flags\n");
                return 1;
            }
            overrides[n_overrides].key = key;
            overrides[n_overrides].value = argv[i];
            n_overrides++;
            continue;
        }

        if (arg[0] == '-' && arg[1] != '\0') {
            fprintf(stderr, "oi: unrecognized flag: %s\n", arg);
            return 1;
        }
        if (prompt != NULL) {
            fprintf(stderr, "oi: unexpected extra argument: %s\n", arg);
            return 1;
        }
        prompt = arg;
    }

    oi_config cfg;
    if (oi_config_init_defaults(&cfg) != OI_OK) {
        fprintf(stderr, "oi: out of memory\n");
        return 1;
    }

    if (config_path != NULL) {
        oi_status st = oi_config_load_file(&cfg, config_path);
        if (st != OI_OK) {
            fprintf(stderr, "oi: failed to load config file '%s': %s\n",
                    config_path, oi_status_str(st));
            oi_config_free(&cfg);
            return 1;
        }
    }

    if (oi_config_load_env(&cfg) != OI_OK) {
        fprintf(stderr, "oi: out of memory loading environment\n");
        oi_config_free(&cfg);
        return 1;
    }
    unsetenv("OI_API_KEY");

    for (size_t i = 0; i < n_overrides; i++) {
        int secret = strcmp(overrides[i].key, "api_key") == 0;
        oi_status st = oi_config_set(&cfg, overrides[i].key, overrides[i].value);
        if (secret) {
            oi_wipe((char *)overrides[i].value, strlen(overrides[i].value));
        }
        if (st != OI_OK) {
            fprintf(stderr, "oi: invalid value for --%s: %s (%s)\n",
                    overrides[i].key, secret ? "<hidden>" : overrides[i].value,
                    oi_status_str(st));
            oi_config_free(&cfg);
            return 1;
        }
    }
    if (cli_use_tls >= 0) {
        cfg.use_tls = cli_use_tls;
    }

    struct oi_cli_login login = {0};
    login.key_from_environment = cfg.api_key != NULL && cfg.api_key[0] != '\0';
    char *saved_credentials = NULL;
    oi_status saved_status =
        oi_cli_credentials_default_path(&saved_credentials);
    if (saved_status == OI_OK) {
        saved_status = oi_cli_login_apply_saved(&cfg, saved_credentials, stderr,
                                                &login.oauth_active,
                                                &login.expires_at);
    }
    free(saved_credentials);
    if (saved_status != OI_OK && saved_status != OI_ERR_NOTFOUND) {
        fprintf(stderr, "oi: failed to load saved credentials: %s\n",
                oi_status_str(saved_status));
        oi_config_free(&cfg);
        return 1;
    }

    int interactive =
        prompt == NULL && !dry_run && isatty(STDIN_FILENO) &&
        isatty(STDOUT_FILENO);
    if (!dry_run && (cfg.api_key == NULL || cfg.api_key[0] == '\0')) {
        if (!interactive) {
            fprintf(stderr, "oi: no API key set (use OI_API_KEY, --api-key, "
                            "or /login in interactive mode)\n");
            oi_config_free(&cfg);
            return 1;
        }
        fprintf(stderr, "oi: not logged in: use /login or set OI_API_KEY\n");
    }
    int automatic_session = interactive && session_id == NULL;
    int owns_prompt = 0;
    if (prompt == NULL && !interactive) {
        oi_status read_status;
        char *stdin_prompt = read_stdin_all(&read_status);
        if (stdin_prompt == NULL) {
            fprintf(stderr, "oi: failed to read stdin: %s\n",
                    oi_status_str(read_status));
            oi_config_free(&cfg);
            return 1;
        }
        if (stdin_prompt[0] == '\0') {
            fprintf(stderr,
                    "oi: no prompt given (pass one as an argument or pipe "
                    "it on stdin)\n");
            free(stdin_prompt);
            oi_config_free(&cfg);
            return 1;
        }
        prompt = stdin_prompt;
        owns_prompt = 1;
    }

    oi_json_writer *w = NULL;
    oi_status st = OI_OK;
    if (!interactive) {
        st = build_request_body(cfg.model, prompt, &w);
        if (st != OI_OK) {
            fprintf(stderr, "oi: failed to build request: %s\n",
                    oi_status_str(st));
            oi_config_free(&cfg);
            if (owns_prompt) {
                free((char *)prompt);
            }
            return 1;
        }
    }

    if (dry_run) {
        size_t body_len;
        const char *body = oi_json_writer_data(w, &body_len);
        (void)body_len;
        printf("host: %s\nport: %d\nuse_tls: %s\npath: %s\nmodel: %s\n",
               cfg.host, cfg.port, cfg.use_tls ? "true" : "false", cfg.path,
               cfg.model);
        printf("request body: %s\n", body);
        oi_json_writer_destroy(w);
        oi_config_free(&cfg);
        if (owns_prompt) {
            free((char *)prompt);
        }
        return 0;
    }

    char log_path[4096] = {0};
    if (session_id != NULL) {
        int log_path_len = snprintf(log_path, sizeof log_path, "%s/%s.oilog",
                                    session_dir, session_id);
        if (log_path_len < 0 ||
            (size_t)log_path_len >= sizeof log_path) {
            fprintf(stderr, "oi: session log path is too long\n");
            oi_json_writer_destroy(w);
            oi_config_free(&cfg);
            if (owns_prompt) {
                free((char *)prompt);
            }
            return 1;
        }
    }

    oi_reactor *reactor = NULL;
    oi_session_registry *sessions = NULL;
    oi_llm_client *client = NULL;
    oi_tool_registry *tools = NULL;
    oi_arena *ephemeral_arena = NULL;
    oi_arena *turn_arena = NULL;
    oi_session *session = NULL;
    struct oi_cli_history_store history_store;
    struct oi_cli_history_replay_state replay_state;
    struct oi_cli_message_list initial_context;
    struct oi_cli_string initial_draft = {0};
    struct oi_cli_persistence persistence = {0};
    struct oi_cli_session_admin session_admin;
    char *switched_metadata_path = NULL;
    char *switched_session_path = NULL;
    struct oi_cli_session_location automatic_location;
    struct oi_cli_automatic_session automatic_context;
    oi_cli_session_location_init(&automatic_location);
    memset(&automatic_context, 0, sizeof automatic_context);
    memset(&session_admin, 0, sizeof session_admin);
    oi_cli_history_store_init(&history_store);
    oi_cli_history_replay_state_init(&replay_state);
    oi_cli_message_list_init(&initial_context);
    struct oi_cli_loop_result loop_result = {0};
    int exit_code = 0;
    char *default_cwd = getcwd(NULL, 0);
    struct oi_cli_string pending_model = {0};
    char *explicit_metadata_path = NULL;
    int model_flag_explicit = 0;
    enum oi_cli_session_model_origin model_origin =
        OI_CLI_SESSION_MODEL_DEFAULT;

    for (size_t i = 0; i < n_overrides; i++) {
        if (strcmp(overrides[i].key, "model") == 0) {
            model_flag_explicit = 1;
            model_origin = OI_CLI_SESSION_MODEL_EXPLICIT;
            break;
        }
    }
    if (default_cwd == NULL) {
        fprintf(stderr, "oi: failed to resolve current working directory\n");
        exit_code = 1;
        goto cleanup;
    }
    st = oi_cli_string_set(&pending_model, cfg.model, strlen(cfg.model));
    if (st != OI_OK) {
        fprintf(stderr, "oi: out of memory\n");
        exit_code = 1;
        goto cleanup;
    }

    reactor = oi_reactor_create();
    sessions = oi_session_registry_create();
    tools = oi_tool_registry_create();
    if (reactor == NULL || sessions == NULL || tools == NULL) {
        fprintf(stderr, "oi: out of memory\n");
        exit_code = 1;
        goto cleanup;
    }
    st = oi_cli_tools_register(tools, "/proc/self/exe");
    if (st != OI_OK) {
        fprintf(stderr, "oi: failed to register built-in tools: %s\n",
                oi_status_str(st));
        exit_code = 1;
        goto cleanup;
    }

    if (session_id != NULL) {
        st = oi_session_create(sessions, session_id, log_path, 0, &session);
        if (st != OI_OK) {
            fprintf(stderr, "oi: failed to open session '%s' at '%s': %s\n",
                    session_id, log_path, oi_status_str(st));
            exit_code = 1;
            goto cleanup;
        }
        size_t damaged = oi_sesslog_damaged_bytes(oi_session_log(session));
        if (damaged > 0) {
            fprintf(stderr,
                    "oi: session log '%s' was damaged: removed %zu bytes; "
                    "the original file is kept as '%s.corrupt'\n",
                    log_path, damaged, log_path);
        }
        st = oi_cli_history_store_load(oi_session_log(session),
                                       &history_store, &replay_state);
        if (st != OI_OK) {
            fprintf(stderr, "oi: failed to replay session: %s\n",
                    oi_status_str(st));
            exit_code = 1;
            goto cleanup;
        }
        int is_new_history = history_store.typed_history.len == 0;
        if (replay_state.needs_transition) {
            struct oi_cli_history_record transition;
            oi_cli_history_record_init(&transition);
            st = oi_cli_history_record_set_transition(
                &transition, replay_state.next_record_id,
                history_store.legacy_messages.len);
            if (st == OI_OK) {
                st = oi_cli_history_store_append(
                    &history_store, &transition, &replay_state);
            }
            oi_cli_history_record_free(&transition);
        }
        if (st == OI_OK && replay_state.needs_repair) {
            struct oi_cli_history repairs;
            oi_cli_history_init(&repairs);
            st = oi_cli_history_build_repairs(&replay_state, &repairs);
            for (size_t i = 0; st == OI_OK && i < repairs.len; i++) {
                st = oi_cli_history_store_append(
                    &history_store, &repairs.records[i], &replay_state);
            }
            oi_cli_history_free(&repairs);
        }
        if (st == OI_OK) {
            st = oi_cli_seed_pending_draft_from_replay(
                &history_store, &replay_state, &initial_draft);
        }
        if (st != OI_OK) {
            fprintf(stderr, "oi: failed to prepare session history: %s\n",
                    oi_status_str(st));
            exit_code = 1;
            goto cleanup;
        }
        for (size_t i = 0; i < replay_state.context_len; i++) {
            st = oi_cli_message_list_append_clone(
                &initial_context, &replay_state.context[i].message);
            if (st != OI_OK) {
                fprintf(stderr, "oi: out of memory restoring context\n");
                exit_code = 1;
                goto cleanup;
            }
        }
        turn_arena = oi_session_arena(session);
        st = oi_cli_session_metadata_path_for_log(log_path, 0,
                                                  &explicit_metadata_path);
        if (st == OI_OK) {
            struct oi_cli_session_restore restore;

            oi_cli_session_restore_init(&restore);
            st = oi_cli_session_restore_settings(
                &history_store, &replay_state, explicit_metadata_path,
                session_id, is_new_history,
                model_flag_explicit ? cfg.model : NULL, cfg.model,
                default_cwd, stderr, &restore);
            if (st == OI_OK) {
                st = oi_config_set(&cfg, "model", restore.model.data);
            }
            if (st == OI_OK) {
                st = oi_cli_string_set(&persistence.model, restore.model.data,
                                       restore.model.len);
            }
            if (st == OI_OK) {
                model_origin = restore.model_origin;
            }
            oi_cli_session_restore_free(&restore);
        }
        if (st != OI_OK) {
            fprintf(stderr, "oi: failed to restore session settings: %s\n",
                    oi_status_str(st));
            exit_code = 1;
            goto cleanup;
        }
        persistence.store = &history_store;
        persistence.state = &replay_state;
        persistence.turn_id = replay_state.next_turn_id;
        persistence.session_path = log_path;
        persistence.metadata_path = explicit_metadata_path;
        persistence.session_id = session_id;
        persistence.last_error = OI_OK;
    } else if (!automatic_session) {
        ephemeral_arena = oi_arena_create(0);
        if (ephemeral_arena == NULL) {
            fprintf(stderr, "oi: out of memory\n");
            exit_code = 1;
            goto cleanup;
        }
        turn_arena = ephemeral_arena;
    }
    session_admin.registry = sessions;
    session_admin.session = &session;
    session_admin.root_override = session_dir_set ? session_dir : NULL;
    session_admin.default_model = cfg.model;
    session_admin.default_cwd = default_cwd;
    session_admin.store = &history_store;
    session_admin.state = &replay_state;
    session_admin.persistence = &persistence;
    session_admin.switched_metadata_path = &switched_metadata_path;
    session_admin.switched_session_path = &switched_session_path;

    if (automatic_session) {
        automatic_context.registry = sessions;
        automatic_context.session = &session;
        automatic_context.root_override =
            session_dir_set ? session_dir : NULL;
        automatic_context.location = &automatic_location;
        automatic_context.store = &history_store;
        automatic_context.state = &replay_state;
        automatic_context.persistence = &persistence;
        automatic_context.pending_model = &pending_model;
        automatic_context.default_cwd = default_cwd;
        automatic_context.diagnostics = stderr;
    }

    struct oi_llm_config llm_cfg = {
        cfg.host, (unsigned short)cfg.port, cfg.use_tls,
        cfg.ca_file, cfg.api_key,           cfg.path,
        cfg.timeout_ms,
    };
    client = login.oauth_active ? oi_llm_client_create_responses(&llm_cfg)
                                : oi_llm_client_create(&llm_cfg);
    if (client == NULL) {
        fprintf(stderr, "oi: out of memory\n");
        exit_code = 1;
        goto cleanup;
    }

    if (tool_output_limit > 0) {
        const char *temporary = getenv("TMPDIR");
        int len = snprintf(tool_output_dir, sizeof tool_output_dir,
                           "%s/oi-tool-output-XXXXXX",
                           temporary != NULL && temporary[0] != '\0'
                               ? temporary
                               : "/tmp");
        char resolved[PATH_MAX];
        if (len < 0 || (size_t)len >= sizeof tool_output_dir ||
            mkdtemp(tool_output_dir) == NULL) {
            tool_output_dir[0] = '\0';
        } else if (realpath(tool_output_dir, resolved) == NULL) {
            remove_tool_output_dir(tool_output_dir);
            tool_output_dir[0] = '\0';
        } else {
            strcpy(tool_output_dir, resolved);
        }
    }
    struct oi_cli_permission permission = {
        .policy = tool_policy,
        .output_dir = tool_output_dir[0] != '\0' ? tool_output_dir : NULL,
    };
    struct oi_cli_loop_config loop_config = {
        .model = cfg.model,
        .max_turns = max_turns,
        .print_usage = report_usage,
        .tool_timeout_ms = cfg.timeout_ms,
        .tool_output_limit = (size_t)tool_output_limit,
        .permission = &permission,
        .out = stdout,
        .err = stderr,
        .initial_context =
            session_id != NULL ? &initial_context : NULL,
        .on_event =
            session_id != NULL ? oi_cli_persist_conversation_event : NULL,
        .event_user_data =
            session_id != NULL ? &persistence : NULL,
    };
    struct oi_cli_status_endpoint status_endpoint = {
        .host = cfg.host,
        .path = cfg.path,
        .port = (unsigned short)cfg.port,
        .use_tls = cfg.use_tls,
    };
    if (oi_cli_credentials_default_path(&login.credentials_path) ==
        OI_ERR_NOMEM) {
        fprintf(stderr, "oi: out of memory\n");
        exit_code = 1;
        goto cleanup;
    }
    oi_llm_client_set_keep_alive(client, 1);
    login.client = client;
    login.reactor = reactor;
    oi_llm_client_set_before_request(client, oi_cli_login_before_request,
                                     &login);
    if (interactive && login.oauth_active) {
        fprintf(stderr, "oi: Using ChatGPT plan. Manage usage: "
                        "https://chatgpt.com/settings/usage\n");
    }
    login.endpoint = &status_endpoint;
    login.ca_file = cfg.ca_file;
    login.timeout_ms = cfg.timeout_ms;
    login.err = stderr;
    if (interactive) {
        struct oi_cli_repl_config repl_config = {
            .model = cfg.model,
            .max_turns = max_turns,
            .tool_timeout_ms = cfg.timeout_ms,
            .tool_output_limit = (size_t)tool_output_limit,
            .endpoint = &status_endpoint,
            .login = &login,
            .request_timeout_ms = cfg.timeout_ms,
            .model_origin = model_origin,
            .permission = &permission,
            .input_fd = STDIN_FILENO,
            .output_fd = STDOUT_FILENO,
            .out = stdout,
            .err = stderr,
            .initial_context =
                session_id != NULL ? &initial_context : NULL,
            .on_event =
                session_id != NULL || automatic_session
                    ? oi_cli_persist_conversation_event
                    : NULL,
            .event_user_data =
                session_id != NULL || automatic_session ? &persistence
                                                        : NULL,
            .prepare =
                automatic_session ? oi_cli_prepare_automatic_session : NULL,
            .prepare_user_data =
                automatic_session ? &automatic_context : NULL,
            .session_id = oi_cli_current_session_id,
            .session_id_user_data = &session,
            .pending_model = automatic_session ? &pending_model : NULL,
            .persist_model = oi_cli_persist_model_setting,
            .persist_model_user_data = &persistence,
            .persist_cwd = oi_cli_persist_cwd_setting,
            .persist_cwd_user_data = &persistence,
            .is_durably_failed = oi_cli_persistence_has_failed,
            .is_durably_failed_user_data = &persistence,
            .persist_queued_input = oi_cli_persist_queued_input,
            .persist_queued_input_user_data = &persistence,
            .persist_queue_resolved = oi_cli_persist_queue_resolved,
            .persist_queue_resolved_user_data = &persistence,
            .persist_checkpoint = oi_cli_persist_checkpoint,
            .persist_checkpoint_user_data = &persistence,
            .status_checkpoint = oi_cli_persist_status_checkpoint,
            .status_checkpoint_user_data = &persistence,
            .initial_draft = initial_draft.data,
            .initial_draft_len = initial_draft.len,
            .session_ops =
                {
                    .user_data = &session_admin,
                    .list = oi_cli_admin_list_sessions,
                    .list_trashed = oi_cli_admin_list_trashed,
                    .current = oi_cli_admin_current_session,
                    .rename = oi_cli_admin_rename_session,
                    .trash = oi_cli_admin_trash_session,
                    .restore = oi_cli_admin_restore_session,
                },
            .switch_session = oi_cli_admin_switch_session,
            .switch_session_user_data = &session_admin,
            .delete_session = oi_cli_admin_delete_session,
            .delete_session_user_data = &session_admin,
            .import_session = oi_cli_admin_import_session,
            .import_session_user_data = &session_admin,
        };
        st = oi_cli_repl_run(client, reactor, turn_arena, tools,
                             &repl_config);
    } else {
        st = oi_cli_loop_run(client, reactor, turn_arena, tools, &loop_config,
                             prompt, &loop_result);
    }
    if (st != OI_OK) {
        fprintf(stderr, "oi: agent loop failed: %s\n", oi_status_str(st));
        if (persistence.last_error != OI_OK && session != NULL) {
            oi_session_fail(session);
        }
        exit_code = 1;
    }

cleanup:
    remove_tool_output_dir(tool_output_dir);
    oi_cli_login_free(&login);
    free(loop_result.assistant_text);
    oi_cli_string_free(&initial_draft);
    oi_cli_message_list_free(&initial_context);
    oi_cli_history_replay_state_free(&replay_state);
    oi_cli_history_store_free(&history_store);
    oi_cli_session_location_free(&automatic_location);
    oi_arena_destroy(ephemeral_arena);
    oi_tool_registry_destroy(tools);
    oi_llm_client_destroy(client);
    oi_session_registry_destroy(sessions);
    oi_reactor_destroy(reactor);
    oi_json_writer_destroy(w);
    oi_config_free(&cfg);
    oi_cli_string_free(&persistence.model);
    oi_cli_string_free(&pending_model);
    free(explicit_metadata_path);
    free(switched_metadata_path);
    free(switched_session_path);
    free(default_cwd);
    if (owns_prompt) {
        free((char *)prompt);
    }
    return exit_code;
}
