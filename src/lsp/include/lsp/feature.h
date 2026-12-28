/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-27
 */
#pragma once

#include "core/slice.h"
#include "core/types.h"
#include "lsp/lsp.h"

typedef enum : u8 {
    LFEAT_NAV_DEFINITION = 0,
    LFEAT_NAV_DECLARATION,
    LFEAT_NAV_TYPE_DEFINITION,
    LFEAT_NAV_REFERENCES,
    LFEAT_NAV_IMPLEMENTATION,
} LfeatNav;

/**
 * open an inlay tooltip at the cursor or send a textDocument/hover request.
 */
[[nodiscard]] ExecStatus lfeat_hover(Lsp* lsp);

/**
 * navigate to a definition, declaration, type definition, references, or implementation.
 */
[[nodiscard]] ExecStatus lfeat_navigate(Lsp* lsp, LfeatNav kind);

/**
 * request completion at the primary cursor while in insert mode.
 */
[[nodiscard]] ExecStatus lfeat_complete(Lsp* lsp);

/**
 * return true when the focused buffer has a ready server offering completion.
 */
[[nodiscard]] bool lfeat_can_complete(Lsp* lsp);

/**
 * request signature help at the primary cursor.
 */
[[nodiscard]] ExecStatus lfeat_signature(Lsp* lsp);

/**
 * cancel superseded requests and fire trigger-character requests after typing scalar.
 */
[[nodiscard]] ExecStatus lfeat_text_typed(Lsp* lsp, u32 scalar);

/**
 * cancel superseded completion and signature requests after deleting text.
 */
[[nodiscard]] ExecStatus lfeat_text_deleted(Lsp* lsp);

/**
 * request document or range formatting for the focused buffer.
 */
[[nodiscard]] ExecStatus lfeat_format(Lsp* lsp);

/**
 * return true when the focused buffer has a ready server offering formatting.
 */
bool lfeat_can_format(Lsp* lsp);

/**
 * request formatting and store the sent request id, or 0 when none was sent.
 */
[[nodiscard]] ExecStatus lfeat_format_request(Lsp* lsp, u64* out_id);

/**
 * cancel an inflight formatting request for buffer_id if still pending.
 */
void lfeat_format_cancel(Lsp* lsp, u32 buffer_id, u64 id);

/**
 * send a textDocument/rename request for new_name at the primary cursor.
 */
[[nodiscard]] ExecStatus lfeat_rename(Lsp* lsp, ByteSlice new_name);

/**
 * request code actions covering the primary selection.
 */
[[nodiscard]] ExecStatus lfeat_code_actions(Lsp* lsp);

/**
 * accept and execute the cached code action at index.
 */
[[nodiscard]] ExecStatus lfeat_action_accept(Lsp* lsp, u64 index);

/**
 * open the rename prompt prefilled with the identifier under the cursor.
 */
[[nodiscard]] ExecStatus lfeat_rename_prompt(Lsp* lsp);

/**
 * run debounced inlay hint, document symbol, and semantic token requests.
 */
[[nodiscard]] ExecStatus lfeat_overlay_tick(Lsp* lsp);

/**
 * return milliseconds until the next overlay debounce expires, or -1 when idle.
 */
i32 lfeat_overlay_timeout_ms(const Lsp* lsp);
