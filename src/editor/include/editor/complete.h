/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#pragma once

#include "core/types.h"
#include "editor/editor.h"
#include "editor/workspace.h"

/**
 * primary typing cursor snapshot as seen by a completion request.
 */
typedef struct {
    u64 head;
    u64 line_start;
    u64 line_end;
    u32 col;
    u32 word_back;
    u32 path_len;
    u32 path_back;
} CompCursor;

constexpr u32 COMP_WORD_SCAN_MAX = 256;

/**
 * inspects the primary cursor to record its line bounds, column, identifier
 * prefix length, and trailing path token lengths.
 *
 * @param edit active edit context, must not be null.
 * @param out destination cursor snapshot, must not be null.
 * @return success on read, or a buffer read or overflow error.
 */
[[nodiscard]] ExecStatus comp_cursor(const EditCtx* edit, CompCursor* out);

/**
 * opens the completion popup for the primary cursor from buffer words, path
 * entries when a path precedes the cursor, and the language server.
 *
 * @param workspace active workspace, must not be null.
 * @param manual true when explicitly triggered by the user.
 * @return success on completion, or a buffer, directory, or LSP error.
 */
[[nodiscard]] ExecStatus comp_open(Workspace* workspace, bool manual);

/**
 * dismisses the completion popup and clears any pending auto-open timer.
 *
 * @param workspace active workspace, must not be null.
 */
void comp_close(Workspace* workspace);

/**
 * dismisses the completion popup and LSP hover and signature popups.
 *
 * @param workspace active workspace, must not be null.
 */
void comp_close_popups(Workspace* workspace);

/**
 * updates an open completion popup or arms idle auto-open after typing one
 * scalar, opening path completions immediately on a slash.
 *
 * @param workspace active workspace, must not be null.
 * @param scalar unicode scalar value that was typed.
 * @return success on completion, or a cursor, filter, or open error.
 */
[[nodiscard]] ExecStatus comp_on_typed(Workspace* workspace, u32 scalar);

/**
 * updates an open completion popup or re-arms idle auto-open after text is
 * deleted at the cursors.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a cursor or filter error.
 */
[[nodiscard]] ExecStatus comp_on_deleted(Workspace* workspace);

/**
 * opens a pending auto-open popup once the completion delay has elapsed since
 * the last keystroke.
 *
 * @param workspace active workspace, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @return success on completion, or an open error.
 */
[[nodiscard]] ExecStatus comp_tick(Workspace* workspace, u64 now_ns);

/**
 * returns milliseconds remaining until comp_tick would open the popup, or
 * negative one when no auto-open is armed.
 *
 * @param workspace active workspace, must not be null.
 * @param now_ns current monotonic timestamp in nanoseconds.
 * @return remaining wait in milliseconds, or negative one when idle.
 */
i32 comp_timeout_ms(const Workspace* workspace, u64 now_ns);

/**
 * prepares completion state for incoming LSP completion candidates matching
 * the given request cursor snapshot.
 *
 * @param workspace active workspace, must not be null.
 * @param cursor cursor snapshot captured for the request, must not be null.
 * @return success on reset.
 */
[[nodiscard]] ExecStatus comp_lsp_begin(Workspace* workspace, const CompCursor* cursor);

/**
 * appends local completion sources after LSP items, filters, and opens the
 * completion popup.
 *
 * @param workspace active workspace, must not be null.
 * @param incomplete true when the server reported an incomplete item list.
 * @return success on completion, or a local gather or filter error.
 */
[[nodiscard]] ExecStatus comp_lsp_finish(Workspace* workspace, bool incomplete);

/**
 * recomputes matching completion candidates in score order for the current
 * prefix, closing the popup if nothing matches or the cursor moved back.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a buffer read or allocation error.
 */
[[nodiscard]] ExecStatus comp_refilter(Workspace* workspace);

/**
 * moves the popup selection up or down by one entry and adjusts scroll offset.
 *
 * @param workspace active workspace, must not be null.
 * @param down true to move toward later items, false toward earlier items.
 */
void comp_move(Workspace* workspace, bool down);

/**
 * replaces the typed prefix at every cursor with the selected candidate and
 * applies its additional edits inside one undo sweep, reopening on directories.
 *
 * @param workspace active workspace, must not be null.
 * @return success on completion, or a sweep, selection, or reopen error.
 */
[[nodiscard]] ExecStatus comp_accept(Workspace* workspace);
