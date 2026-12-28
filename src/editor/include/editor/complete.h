/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"
#include "editor/comp_types.h"
#include "editor/editor.h"
#include "editor/workspace.h"

#include <stdint.h>

/* The primary typing cursor as a completion request sees it. */
typedef struct {
    uint64_t head;
    uint64_t line_start;
    uint64_t line_end;
    uint32_t col;
    uint32_t word_back;
    uint32_t path_len;
    uint32_t path_back;
} CompCursor;

constexpr uint32_t COMP_WORD_SCAN_MAX = 256;

/*
 * word_back counts the identifier bytes before the cursor. path_len is nonzero when a path
 * precedes the cursor (see comp_path_token) and then path_back is the length of its last
 * component.
 */
[[nodiscard]] ExecStatus comp_cursor(const EditCtx* ed, CompCursor* out);

/*
 * Opens the popup for the primary cursor from every source: words of the open buffers, the
 * entries of the directory a path before the cursor names, and the language server, whose answer
 * joins later. Words join when manual or when the prefix has reached completion_min_chars; a
 * path in front of the cursor replaces words. Nothing opens when no candidate matches yet,
 * except that a manual request says so when nothing can ever arrive.
 */
[[nodiscard]] ExecStatus comp_open(Workspace* ws, bool manual);

/* Dismisses the popup and any pending auto-open. */
void comp_close(Workspace* ws);

/* Dismisses the completion popup and the language server's hover and signature popups. */
void comp_close_popups(Workspace* ws);

/*
 * Insert-mode hooks, called after one scalar was typed or text was deleted at the cursors. They
 * narrow or close an open popup and arm the idle auto-open (at ws->last_edit_ns); typing a slash
 * after a path opens it at once.
 */
[[nodiscard]] ExecStatus comp_on_typed(Workspace* ws, uint32_t scalar);
[[nodiscard]] ExecStatus comp_on_deleted(Workspace* ws);

/* Opens a pending auto-open once completion_delay milliseconds passed since the last keystroke. */
[[nodiscard]] ExecStatus comp_tick(Workspace* ws, uint64_t now_ns);

/* Milliseconds until comp_tick would open the popup, or -1 when nothing is pending. */
int32_t comp_timeout_ms(const Workspace* ws, uint64_t now_ns);

/*
 * Language server answers: comp_lsp_begin empties the candidates and records the request
 * context, the caller appends CompItems of source COMP_SRC_LSP, and comp_lsp_finish adds the
 * local sources, filters and opens the popup.
 */
[[nodiscard]] ExecStatus comp_lsp_begin(Workspace* ws, const CompCursor* cur);
[[nodiscard]] ExecStatus comp_lsp_finish(Workspace* ws, bool incomplete);

/*
 * Recomputes which candidates match the text typed since the request, best first, and keeps the
 * selection on the first. The popup closes when nothing matches or the cursor left the line or
 * moved before the start of the word.
 */
[[nodiscard]] ExecStatus comp_refilter(Workspace* ws);
void comp_move(Workspace* ws, bool down);

/*
 * Replaces, at every cursor, the typed word (or the range the server named) by the selected
 * candidate's text and applies its additional edits, all as one sweep inside the open insert
 * group. A failure leaves the text untouched and says why. Accepting a directory reopens the
 * popup inside it.
 */
[[nodiscard]] ExecStatus comp_accept(Workspace* ws);
