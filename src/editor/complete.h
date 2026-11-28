#pragma once

#include "core/types.h"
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
} CompCursor;

constexpr uint32_t COMP_WORD_SCAN_MAX = 256;

bool comp_is_word_byte(uint8_t byte);
[[nodiscard]] ExecStatus comp_cursor(const EditCtx* ed, CompCursor* out);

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
 * group. A failure leaves the text untouched and says why.
 */
[[nodiscard]] ExecStatus comp_accept(Workspace* ws);
