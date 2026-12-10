#pragma once

#include "core/arena.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"

#include <stdint.h>

/*
 * Startup and reload of the configuration. languages.toml is read first and merged into the
 * grammar registry, the language server configuration and the language table; the rc file
 * follows, so its directives (language, grammar, highlights, lsp, lsp_root) override the same
 * keys. Problems in either file are recorded for :config-errors (with file and line, plus key
 * path in languages.toml), the offending entry or line is skipped, and loading continues.
 * STATUS_ERR_OOM is propagated, and an unreadable explicit rc_path returns ex_load_rc's error.
 *
 * languages_path and rc_path name explicit files (empty for the default under
 * XDG_CONFIG_HOME); skip_rc and skip_languages leave the respective file unread. The paths
 * and skip flags are remembered for reload.
 */
[[nodiscard]] ExecStatus config_load(
    Workspace* ws,
    Arena* scratch,
    ByteSlice languages_path,
    ByteSlice rc_path,
    bool skip_rc,
    bool skip_languages
);

/*
 * Resets keymaps, options and palette to their defaults, forgets the language table and the
 * language server configuration, reads both files again and restarts the running servers whose
 * command or settings changed. Loaded grammars stay loaded: a changed grammar path needs a
 * restart of the editor.
 */
[[nodiscard]] ExecStatus config_reload(Workspace* ws, Arena* scratch);

/* Opens a location picker listing the problems of the last load, or says there are none. */
[[nodiscard]] ExecStatus config_show_errors(Workspace* ws, Arena* scratch);

/*
 * Formatting. config_format runs the focused language's external formatter through the filter
 * layer when it has one and no language server can format, or when prefer_formatter is set,
 * and otherwise asks the language server.
 *
 * config_write is the front of :w for a buffer whose language sets format_on_save: it starts
 * the formatter and sets *out_deferred, and the save then happens from config_format_service
 * once the formatter finished, failed or the bounded wait ran out. When it leaves *out_deferred
 * false the caller saves as usual.
 */
[[nodiscard]] ExecStatus config_format(Workspace* ws);
[[nodiscard]] ExecStatus config_write(
    Workspace* ws,
    bool force,
    bool then_quit,
    bool* out_deferred
);

/* Saves the buffer of a finished or timed out format-on-save write. */
[[nodiscard]] ExecStatus config_format_service(Workspace* ws, Arena* scratch, uint64_t now_ns);

/* Milliseconds until the service must run (0 when it is due, -1 when nothing waits). */
int32_t config_format_timeout_ms(const Workspace* ws, uint64_t now_ns);

/* The formatter of a format-on-save write ended; ok says the text was formatted. */
void config_format_done(Workspace* ws, uint32_t buffer, bool ok);
void config_format_lsp_done(Workspace* ws, uint32_t buffer, bool ok);
