/*
 * author: Walter Linhares
 * created: 2026-10-10
 * modified: 2026-12-31
 */
#pragma once

#include "buffer/buffer.h"
#include "buffer/undo.h"
#include "core/types.h"
#include "selection/selection.h"

/**
 * wrap every selection with delimiter characters matching key in one undo group.
 *
 * accepts bracket pairs, b/B aliases, quotes, or any valid scalar codepoint used for both
 * sides. resulting selections cover their inserted delimiters and preserve direction.
 *
 * @param buffer non-null buffer without an open edit group
 * @param set non-null selection set snapped, normalized, and updated on success only
 * @param key unicode codepoint naming the delimiter pair
 * @param out_undo_id optional output receiving the resulting undo node id
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad key, or edit error
 */
[[nodiscard]] ExecStatus surround_add(
    Buffer* buffer,
    SelectionSet* set,
    u32 key,
    UndoId* out_undo_id
);

/**
 * delete the nearest surrounding ASCII delimiter pair for every selection.
 *
 * leaves the buffer unchanged and returns STATUS_ERR_NOT_FOUND when any selection lacks a
 * matching surrounding pair.
 *
 * @param buffer non-null buffer without an open edit group
 * @param set non-null selection set snapped, normalized, and updated on success only
 * @param key ASCII codepoint naming the pair to delete
 * @param out_undo_id optional output receiving the resulting undo node id
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for non-ASCII key,
 * STATUS_ERR_NOT_FOUND when missing, or edit error
 */
[[nodiscard]] ExecStatus surround_delete(
    Buffer* buffer,
    SelectionSet* set,
    u32 key,
    UndoId* out_undo_id
);

/**
 * replace the nearest surrounding ASCII delimiter pair for every selection.
 *
 * leaves the buffer unchanged and returns STATUS_ERR_NOT_FOUND when any selection lacks a
 * matching source pair.
 *
 * @param buffer non-null buffer without an open edit group
 * @param set non-null selection set snapped, normalized, and updated on success only
 * @param from_key ASCII codepoint naming the existing delimiter pair
 * @param to_key unicode codepoint naming the replacement delimiter pair
 * @param out_undo_id optional output receiving the resulting undo node id
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID for bad keys,
 * STATUS_ERR_NOT_FOUND when missing, or edit error
 */
[[nodiscard]] ExecStatus surround_replace(
    Buffer* buffer,
    SelectionSet* set,
    u32 from_key,
    u32 to_key,
    UndoId* out_undo_id
);
