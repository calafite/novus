/*
 * author: Walter Linhares
 * created: 2026-11-28
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/workspace.h"
#include "selection/selection.h"

/**
 * single replacement within a batch of non-overlapping edits targeting the
 * original buffer coordinates before any edit applies.
 */
typedef struct {
    u64 start;
    u64 end;
    u64 text_off;
    u64 text_len;
    u32 order;
    u32 tag;
} TextEdit;

/**
 * staged collection of text edits pairing edit metadata with a contiguous
 * replacement text blob.
 */
typedef struct {
    Allocator allocator;
    ByteBuffer* edits;
    ByteBuffer* text;
} TextEditList;

/**
 * initializes an empty text edit list.
 *
 * @param list edit list to initialize, must not be null.
 * @param allocator allocator used for edit and text storage.
 */
void tedit_init(TextEditList* list, Allocator allocator);

/**
 * releases all heap buffers owned by a text edit list.
 *
 * @param list edit list to destroy, must not be null.
 */
void tedit_destroy(TextEditList* list);

/**
 * resets a text edit list to empty while retaining allocated buffer capacity.
 *
 * @param list edit list to clear, must not be null.
 */
void tedit_clear(TextEditList* list);

/**
 * returns the number of edits currently stored in a text edit list.
 *
 * @param list edit list to inspect, must not be null.
 * @return number of staged text edits.
 */
[[nodiscard]] u64 tedit_count(const TextEditList* list);

/**
 * returns a read-only pointer to the contiguous array of staged text edits.
 *
 * @param list edit list to inspect, must not be null.
 * @return pointer to staged edit entries, or null when empty.
 */
[[nodiscard]] const TextEdit* tedit_items(const TextEditList* list);

/**
 * returns the replacement text slice associated with an edit in the list.
 *
 * @param list edit list owning the text payload, must not be null.
 * @param edit edit descriptor belonging to the list, must not be null.
 * @return byte slice pointing into the list text storage.
 */
[[nodiscard]] ByteSlice tedit_text(const TextEditList* list, const TextEdit* edit);

/**
 * appends a replacement edit covering a byte range in pre-edit coordinates,
 * preserving insertion order and caller tag across sorting.
 *
 * @param list destination edit list, must not be null.
 * @param start inclusive start byte offset of the replaced range.
 * @param end exclusive end byte offset of the replaced range.
 * @param text replacement bytes; pointer must be valid when non-empty.
 * @param tag caller-defined label preserved across sorting, or zero for none.
 * @return success on append, overflow if edit capacity is exceeded, or an
 * out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_push(
    TextEditList* list,
    u64 start,
    u64 end,
    ByteSlice text,
    u32 tag
);

/**
 * sorts staged edits in buffer order while preserving insertion order for
 * equal starts, validates all ranges against the buffer byte length, and
 * optionally merges adjacent edits when either is a pure insertion.
 *
 * @param list edit list to sort and validate, must not be null.
 * @param total total byte length of the target buffer.
 * @param merge_touching true to merge touching insertion edits for sweep safety.
 * @return success when valid, or an invalid-range or out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_prepare(TextEditList* list, u64 total, bool merge_touching);

/**
 * converts a prepared edit list into a normalized selection set and matching
 * array of replacement slices suitable for a sweep edit.
 *
 * @param list prepared edit list to convert, must not be null.
 * @param out_set destination selection set, must not be null.
 * @param out_texts destination byte buffer receiving replacement slices, must
 * not be null.
 * @return success on conversion, invalid if edits collapse during
 * normalization, or an out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_to_set(
    const TextEditList* list,
    SelectionSet* out_set,
    ByteBuffer* out_texts
);

/**
 * prepares and applies a text edit list to a buffer as a single undo group,
 * remapping all views of the buffer. leaves the buffer unchanged if any edit
 * range is invalid. the buffer must not already have an open edit group.
 *
 * @param workspace workspace owning the target buffer, must not be null.
 * @param buffer target buffer identifier.
 * @param list staged edit list sorted and applied in place, must not be null.
 * @return success on commit or empty list, invalid if ranges fail validation,
 * or a sweep or out-of-memory error.
 */
[[nodiscard]] ExecStatus tedit_apply(Workspace* workspace, BufferId buffer, TextEditList* list);
