/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-27
 */
#pragma once

#include "core/arena.h"
#include "core/mem.h"
#include "core/proc.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "lsp/lsp.h"

#include <stdint.h>

constexpr uint32_t LSP_INIT_TIMEOUT_MS = 60000;
constexpr uint32_t LSP_SHUTDOWN_MS = 1500;
constexpr uint32_t LSP_CONFIG_NONE = UINT32_MAX;

/*
 * The language server client as the editor sees it. Servers are configured per language,
 * started when a buffer of that language needs one and driven by the host's poll loop; every
 * function either returns at once or does a bounded amount of non-blocking work, except
 * lsp_shutdown_all, which is the one bounded wait at teardown. Recoverable problems (a server
 * that cannot start, crashes, or speaks nonsense) become status messages; only
 * STATUS_ERR_OOM is returned as an error.
 *
 * Each buffer binds to at most one server, chosen by its language name and workspace root.
 * lsp_sync_buffer re-evaluates that binding and is safe to call whenever the language, path or
 * configuration may have changed.
 */

[[nodiscard]] ExecStatus lsp_set_server(Workspace* ws, ByteSlice lang, ByteSlice command);
[[nodiscard]] ExecStatus lsp_set_root_markers(
    Workspace* ws,
    ByteSlice lang,
    const ByteSlice* markers,
    uint32_t count
);
uint32_t lsp_config_find(const Lsp* lsp, ByteSlice lang);

/*
 * Sets the server configuration of a language as JSON text (it must be one JSON value): sent as
 * initializationOptions and answered to workspace/configuration requests by section path. It
 * binds no buffer; running servers keep what they started with.
 */
[[nodiscard]] ExecStatus lsp_set_settings(Workspace* ws, ByteSlice lang, ByteSlice json);

/* Forgets every configured command, root marker and setting, keeping the running servers. */
void lsp_clear_configs(Workspace* ws);

/*
 * Stops the running servers whose command or settings differ from the configuration and binds
 * buffers again, which starts a fresh server where one is still configured.
 */
[[nodiscard]] ExecStatus lsp_restart_changed(Workspace* ws);

/*
 * The name a buffer's language server is configured under: a user language's name, else the
 * name of the built-in lexer; false for plain text and unsaved buffers.
 */
bool lsp_buffer_language(const Workspace* ws, const BufferSlot* slot, ByteSlice* out_lang);

/* Nearest ancestor of the file holding a marker of cfg, else one holding .git, else its dir. */
[[nodiscard]] ExecStatus lsp_find_root(
    Arena* scratch,
    ByteSlice file_path,
    const LspConfig* cfg,
    HeapBuf* out_root
);

[[nodiscard]] ExecStatus lsp_sync_buffer(Workspace* ws, BufferId buffer);
[[nodiscard]] ExecStatus lsp_sync_all(Workspace* ws);

/* The server a buffer is bound to and that has finished its handshake, or null. */
LspServer* lsp_server_of(Workspace* ws, BufferId buffer);

/* Sends didClose and forgets the server; the buffer keeps no diagnostics. */
void lsp_detach_buffer(Workspace* ws, BufferId buffer);

/* Stops the servers of lang (all when empty) and starts them again for their buffers. */
[[nodiscard]] ExecStatus lsp_restart(Workspace* ws, ByteSlice lang);

/* Begins a graceful shutdown of the servers of lang (all when empty). */
void lsp_stop(Workspace* ws, ByteSlice lang);

/*
 * The buffer's text changed. Every committed change set, undo step chain and save must come
 * through here so the server's copy never diverges and diagnostics keep their place.
 */
[[nodiscard]] ExecStatus lsp_on_changes(Workspace* ws, BufferId buffer, const ChangeSet* changes);
[[nodiscard]] ExecStatus lsp_on_undo_steps(
    Workspace* ws,
    BufferId buffer,
    const UndoStep* steps,
    uint64_t count
);
void lsp_on_saved(Workspace* ws, BufferId buffer);

/*
 * Poll integration, called once per host loop iteration while lsp_has_servers holds.
 * lsp_poll_fds lists the descriptors worth waiting on (stdin only while output is queued),
 * lsp_poll_timeout_ms is how long the host may sleep (-1 for as long as it likes) and
 * lsp_handle_poll services every server regardless of which descriptor woke the host:
 * reads, writes, completed handshakes, deadlines and exits. *out_changed tells the host the
 * visible state changed.
 */
bool lsp_has_servers(const Workspace* ws);
uint32_t lsp_poll_fds(const Workspace* ws, PollEntry* out, uint32_t cap);
int32_t lsp_poll_timeout_ms(const Workspace* ws);
[[nodiscard]] ExecStatus lsp_handle_poll(Workspace* ws, bool* out_changed);

/*
 * Runs the debounced background requests (inlay hints, the symbol outline) that the editor's
 * current view calls for; the host calls it after each render so a scroll arms its debounce.
 */
[[nodiscard]] ExecStatus lsp_tick(Workspace* ws);

/*
 * Asks every server to shut down and services them until all are gone or budget_ms has
 * passed in total, then kills what is left. This blocks for at most the budget.
 */
void lsp_shutdown_all(Workspace* ws, uint32_t budget_ms);
