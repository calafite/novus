#pragma once

#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "selection/selection.h"

#include <stdint.h>

/*
 * A batch of replacements of one buffer, every range in coordinates of the text before any of
 * them applies, which is what a language server sends. tag is the caller's label for an edit
 * and survives sorting; 0 means none.
 */
typedef struct {
    uint64_t start;
    uint64_t end;
    uint64_t text_off;
    uint64_t text_len;
    uint32_t order;
    uint32_t tag;
} TextEdit;

typedef struct {
    HeapBuf edits;
    HeapBuf text;
} TextEditList;

void tedit_init(TextEditList* list);
void tedit_destroy(TextEditList* list);
void tedit_clear(TextEditList* list);
uint64_t tedit_count(const TextEditList* list);
const TextEdit* tedit_items(const TextEditList* list);
ByteSlice tedit_text(const TextEditList* list, const TextEdit* edit);

[[nodiscard]] ExecStatus tedit_push(
    TextEditList* list,
    uint64_t start,
    uint64_t end,
    ByteSlice text,
    uint32_t tag
);

/*
 * Orders the edits (equal starts keep their insertion order) and checks them against a buffer
 * of total bytes: STATUS_ERR_INVALID for a range past the end, an inverted range or two edits
 * that overlap. Touching edits where either is an insertion merge into one when merge_touching
 * is set, which keeps the sweep's selections apart; otherwise they stay as they are.
 */
[[nodiscard]] ExecStatus tedit_prepare(TextEditList* list, uint64_t total, bool merge_touching);

/* Builds the sweep inputs for a prepared list: one selection and one text per edit. */
[[nodiscard]] ExecStatus tedit_to_set(
    const TextEditList* list,
    SelectionSet* out_set,
    HeapBuf* out_texts
);

/*
 * Applies a list to a buffer as one undo group with the sweep every selection edit uses and
 * remaps every view of it. The buffer's group must not be open. The group's selection blobs
 * are the focused view's when it shows the buffer, else the edited ranges. STATUS_ERR_INVALID
 * (nothing changed) when the list does not fit the buffer.
 */
[[nodiscard]] ExecStatus tedit_apply(Workspace* ws, BufferId buffer, TextEditList* list);
