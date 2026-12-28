/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"

#include <stdint.h>

typedef enum : uint8_t {
    LFEAT_NAV_DEFINITION = 0,
    LFEAT_NAV_DECLARATION,
    LFEAT_NAV_TYPE_DEFINITION,
    LFEAT_NAV_REFERENCES,
    LFEAT_NAV_IMPLEMENTATION,
} LfeatNav;

/*
 * The editor-facing language server features. Each acts on the focused view and buffer, sends
 * its request and returns at once; the answer is applied from the host's poll loop. Problems the
 * user can act on (no server, unsupported by it, nothing found, an error answer) become status
 * messages and the call still returns STATUS_OK; only STATUS_ERR_OOM is an error. Without client
 * support each call only says so.
 */
[[nodiscard]] ExecStatus lfeat_hover(Workspace* ws);
[[nodiscard]] ExecStatus lfeat_navigate(Workspace* ws, LfeatNav kind);

/* Requests completion at the primary cursor; the answer joins the popup (see comp_lsp_finish). */
[[nodiscard]] ExecStatus lfeat_complete(Workspace* ws);
/* True when the focused buffer has a ready language server that offers completion. */
[[nodiscard]] bool lfeat_can_complete(Workspace* ws);
[[nodiscard]] ExecStatus lfeat_signature(Workspace* ws);

/*
 * Insert-mode hooks, called after text was typed (one scalar) or deleted at the cursors. They
 * cancel a completion request the edit superseded and issue the requests the server's trigger
 * characters ask for; the popup itself is the completion engine's (see comp_on_typed).
 */
[[nodiscard]] ExecStatus lfeat_text_typed(Workspace* ws, uint32_t scalar);
[[nodiscard]] ExecStatus lfeat_text_deleted(Workspace* ws);

[[nodiscard]] ExecStatus lfeat_format(Workspace* ws);

/* True when the focused buffer has a ready language server that can format it. */
bool lfeat_can_format(Workspace* ws);

/*
 * Like lfeat_format, and reports the id of the request it sent (0 when none was sent) so that
 * the caller can wait for or cancel it.
 */
[[nodiscard]] ExecStatus lfeat_format_request(Workspace* ws, uint64_t* out_id);
void lfeat_format_cancel(Workspace* ws, BufferId buffer, uint64_t id);
[[nodiscard]] ExecStatus lfeat_rename(Workspace* ws, ByteSlice new_name);
[[nodiscard]] ExecStatus lfeat_code_actions(Workspace* ws);
[[nodiscard]] ExecStatus lfeat_action_accept(Workspace* ws, uint64_t index);

/* Opens the rename prompt, prefilled with the identifier under the cursor. */
[[nodiscard]] ExecStatus lfeat_rename_prompt(Workspace* ws);

/*
 * Keeps the focused buffer's inlay hints and symbol outline current: arms a debounce when the
 * text changed or the view moved and sends the request once it has passed. Requests are silent
 * and a server without the capability costs nothing. lfeat_overlay_timeout_ms is how long the
 * host may sleep before a debounce falls due (-1 for as long as it likes).
 */
[[nodiscard]] ExecStatus lfeat_overlay_tick(Workspace* ws);
int32_t lfeat_overlay_timeout_ms(const Workspace* ws);
