#pragma once

#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/types.h"
#include "selection/selection.h"

#include <stdint.h>

/*
 * Each function applies one edit group to the buffer (one undo node whose pre and post
 * selections are the set before and after) and updates the set in place. Keys name pairs as in
 * the text objects: either char of ( ) [ ] { } < >, b and B for parentheses and braces, and
 * quotes; any other codepoint surrounds with itself. out_undo_id may be null and receives the
 * unchanged current id when nothing was edited. Positions are snapped to grapheme boundaries
 * first. Callers should reset any goal columns afterwards.
 *
 * surround_add: wraps every selection; each resulting selection covers its delimiters and keeps
 * its direction.
 *
 * surround_delete / surround_replace: for each selection find the nearest pair around its
 * cursor (the key must be ASCII, scanning is bounded by TEXTOBJ_SCAN_LIMIT) and delete or
 * replace its two delimiters. Selections that share a pair edit it once. If any selection has
 * no surrounding pair nothing is changed and STATUS_ERR_NOT_FOUND is returned. Selections keep
 * their text; one that sat on a deleted delimiter becomes the cell after it.
 */
[[nodiscard]] ExecStatus surround_add(
    Buffer* buf,
    SelectionSet* set,
    uint32_t key,
    UndoId* out_undo_id
);
[[nodiscard]] ExecStatus surround_delete(
    Buffer* buf,
    SelectionSet* set,
    uint32_t key,
    UndoId* out_undo_id
);
[[nodiscard]] ExecStatus surround_replace(
    Buffer* buf,
    SelectionSet* set,
    uint32_t from_key,
    uint32_t to_key,
    UndoId* out_undo_id
);
