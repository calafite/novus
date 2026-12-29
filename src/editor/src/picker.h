/*
 * author: Walter Linhares
 * created: 2026-11-06
 * modified: 2026-12-28
 */
#pragma once

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/slice.h"
#include "core/types.h"
#include "term/input.h"

typedef struct Workspace Workspace;
typedef struct PickerPreviewCache PickerPreviewCache;

typedef enum : u8 {
    PICKER_FILES = 0,
    PICKER_BUFFERS,
    PICKER_DIAGNOSTICS,
    PICKER_LOCATIONS,
    PICKER_ACTIONS,
    PICKER_KEYHELP,
    PICKER_GRAMMARS,
    PICKER_GREP,
    PICKER_SCRIPT,
} PickerKind;

typedef struct {
    u32 label_off;
    u32 label_len;
    u32 path_off;
    u32 path_len;
    u32 value_off;
    u32 value_len;
    u32 buffer_id;
    u64 pos;
    u32 line;
    u32 col;
} PickerItem;

typedef struct {
    u32 item_idx;
    i32 score;
} PickerMatch;

typedef struct {
    Allocator allocator;
    PickerKind kind;
    ByteBuffer* query;
    u32 cursor;
    ByteBuffer* strings;
    ByteBuffer* items;
    ByteBuffer* matches;
    u32 selected;
    u32 scroll_top;
    u32 script_cb;
    PickerPreviewCache* preview;
} PickerState;

/**
 * parameters for appending one item into caller-owned picker list buffers.
 */
typedef struct {
    ByteSlice label;
    ByteSlice path;
    ByteSlice value;
    u32 buffer_id;
    u64 position;
    u32 line;
} PickerItemSpec;

/**
 * initialize picker state buffers and selection indices to empty defaults.
 *
 * @param picker picker state to initialize, must not be null.
 * @param allocator allocator used for picker buffers.
 */
void picker_init(PickerState* picker, Allocator allocator);

/**
 * release all heap buffers owned by picker and reset its fields to zero.
 *
 * @param picker picker state to destroy, must not be null.
 */
void picker_destroy(PickerState* picker);

/**
 * clear picker contents and return the workspace to normal mode.
 *
 * @param workspace active workspace owning the picker, must not be null.
 */
void picker_close(Workspace* workspace);

/**
 * walk root_dir recursively, respecting gitignore rules, and open a file picker.
 *
 * @param workspace active workspace to switch into picker mode, must not be null.
 * @param scratch temporary arena used for filesystem probes, must not be null.
 * @param root_dir directory root to traverse; empty or "." walks the current directory.
 * @return success on completion, or a filesystem or allocation error.
 */
[[nodiscard]] ExecStatus picker_open_files(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice root_dir
);

/**
 * populate and open the picker with all buffers currently registered in workspace.
 *
 * @param workspace active workspace to inspect and switch into picker mode, must not be null.
 * @return success on completion, overflow on string limits, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_open_buffers(Workspace* workspace);

/**
 * open a picker listing the focused buffer's diagnostics; accepting moves the cursor there.
 *
 * @param workspace active workspace owning the focused view and diagnostics, must not be null.
 * @return success on completion, overflow on string limits, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_open_diagnostics(Workspace* workspace);

/**
 * open a picker listing all catalogued tree-sitter grammars and their load status.
 *
 * @param workspace active workspace owning the grammar registry, must not be null.
 * @param scratch temporary arena used when checking installed libraries, must not be null.
 * @return success on completion, or a filesystem, overflow, or allocation error.
 */
[[nodiscard]] ExecStatus picker_open_grammars(Workspace* workspace, Arena* scratch);

/**
 * open a picker over caller-built buffers and transfer ownership of both buffers to workspace.
 *
 * a locations item stores a file path and byte offset; an actions item stores its index in pos.
 *
 * @param workspace active workspace to switch into picker mode, must not be null.
 * @param kind picker behavior variant controlling accept handling.
 * @param strings byte buffer holding label and path bytes, cleared to null on transfer, must not be
 * null.
 * @param items byte buffer holding PickerItem records, cleared to null on transfer, must not be
 * null.
 * @return success on completion, or an allocation error during initial filtering.
 */
[[nodiscard]] ExecStatus picker_open_list(
    Workspace* workspace,
    PickerKind kind,
    ByteBuffer** strings,
    ByteBuffer** items
);

/**
 * open a script-backed picker transferring ownership of strings and items to workspace.
 *
 * on accept, closes the picker first and invokes the script callback with value (or label
 * when empty). on cancel or close, releases the callback GC root cleanly.
 *
 * @param workspace active workspace to switch into picker mode, must not be null.
 * @param strings byte buffer holding label, path, and value bytes, cleared to null on transfer.
 * @param items byte buffer holding PickerItem records, cleared to null on transfer.
 * @param callback_id nonzero script VM callback identifier owned by the picker on success.
 * @return success on completion, or an allocation error during initial filtering.
 */
[[nodiscard]] ExecStatus picker_open_script(
    Workspace* workspace,
    ByteBuffer** strings,
    ByteBuffer** items,
    u32 callback_id
);

/**
 * append one item to caller-owned picker buffers, copying label and path bytes into strings.
 *
 * @param strings destination byte buffer for concatenated label and path bytes, must not be null.
 * @param items destination array buffer for PickerItem entries, must not be null.
 * @param spec item label, path, buffer identifier, and payload position, must not be null.
 * @return success on completion, overflow if offsets exceed u32, or an allocation error.
 */
[[nodiscard]] ExecStatus picker_push_spec(
    ByteBuffer* strings,
    ByteBuffer* items,
    const PickerItemSpec* spec
);

/**
 * compatibility macro forwarding six-argument item pushes to picker_push_spec.
 *
 * @param strings_ptr destination byte buffer for label and path bytes.
 * @param items_ptr destination array buffer for PickerItem entries.
 * @param label_val display label byte slice.
 * @param path_val associated path byte slice.
 * @param buffer_id_val raw buffer identifier or zero.
 * @param pos_val byte offset or action index stored in PickerItem.pos.
 */
#define picker_list_push(strings_ptr, items_ptr, label_val, path_val, buffer_id_val, pos_val) \
    picker_push_spec( \
        (strings_ptr), (items_ptr), \
        &(const PickerItemSpec){ \
            .label = (label_val), \
            .path = (path_val), \
            .buffer_id = (buffer_id_val), \
            .position = (pos_val), \
        } \
    )

/**
 * compute the picker's fuzzy match score for query against label.
 *
 * @param label candidate text to score.
 * @param query fuzzy pattern to match against label.
 * @param out_score optional output receiving the computed score when matched.
 * @return true when query matches label as a subsequence, false otherwise.
 */
bool picker_fuzzy_score(ByteSlice label, ByteSlice query, i32* out_score);

/**
 * process a key or paste input event while the workspace is in picker mode.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena for transient copies and paste filtering, must not be null.
 * @param event input event to handle, must not be null.
 * @return success on completion, or an allocation or action error.
 */
[[nodiscard]] ExecStatus picker_handle_key(
    Workspace* workspace,
    Arena* frame,
    const InputEvent* event
);

/**
 * select the match at index, and accept it like enter when accept is true.
 *
 * indices at or past the current match count are ignored.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena passed to accept handling, must not be null.
 * @param index zero-based index into the current filtered match list.
 * @param accept true to accept the clicked match immediately after selecting it.
 * @return success on completion, or an error from accept handling.
 */
[[nodiscard]] ExecStatus picker_click(Workspace* workspace, Arena* frame, u32 index, bool accept);

/**
 * shift the picker selection by one match in response to a scroll wheel event.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param down true to advance toward later matches, false to move earlier.
 */
void picker_wheel(Workspace* workspace, bool down);

/**
 * return the total number of unfiltered items stored in picker.
 *
 * @param picker picker state to inspect, must not be null.
 * @return number of PickerItem entries currently stored.
 */
u32 picker_item_count(const PickerState* picker);

/**
 * return the number of items matching the current query.
 *
 * @param picker picker state to inspect, must not be null.
 * @return number of PickerMatch entries currently stored.
 */
u32 picker_match_count(const PickerState* picker);

/**
 * return a read-only pointer to the item at index in the unfiltered list.
 *
 * caller must ensure index is strictly less than picker_item_count(picker).
 *
 * @param picker picker state to inspect, must not be null.
 * @param index zero-based item index.
 * @return pointer to the requested PickerItem.
 */
const PickerItem* picker_item_at(const PickerState* picker, u32 index);

/**
 * return a read-only pointer to the match record at index in the filtered list.
 *
 * caller must ensure index is strictly less than picker_match_count(picker).
 *
 * @param picker picker state to inspect, must not be null.
 * @param index zero-based match index.
 * @return pointer to the requested PickerMatch.
 */
const PickerMatch* picker_match_at(const PickerState* picker, u32 index);

/**
 * return a byte slice viewing the label text of item inside picker's string buffer.
 *
 * @param picker picker state owning the string buffer, must not be null.
 * @param item item record belonging to picker, must not be null.
 * @return byte slice referencing item's label bytes.
 */
ByteSlice picker_item_label(const PickerState* picker, const PickerItem* item);

/**
 * return a byte slice viewing the path text of item inside picker's string buffer.
 *
 * @param picker picker state owning the string buffer, must not be null.
 * @param item item record belonging to picker, must not be null.
 * @return byte slice referencing item's path bytes.
 */
ByteSlice picker_item_path(const PickerState* picker, const PickerItem* item);

/**
 * return a byte slice viewing the optional value text of item inside picker's string buffer.
 *
 * @param picker picker state owning the string buffer, must not be null.
 * @param item item record belonging to picker, must not be null.
 * @return byte slice referencing item's value bytes, or empty when absent.
 */
ByteSlice picker_item_value(const PickerState* picker, const PickerItem* item);

/**
 * compute how many list rows fit inside the picker box for the terminal size.
 *
 * @param term_rows terminal height in rows.
 * @param term_cols terminal width in columns.
 * @return number of visible list rows, or zero when either dimension is zero.
 */
u32 picker_visible_rows(u16 term_rows, u16 term_cols);

/**
 * record byte offsets in label corresponding to the optimal fuzzy match of query.
 *
 * @param label candidate text to match against.
 * @param query fuzzy query string.
 * @param out_positions output array receiving matched byte offsets; may be null if capacity is
 * zero.
 * @param capacity maximum number of byte offsets that fit in out_positions.
 * @return number of offsets written into out_positions, or zero on empty query or mismatch.
 */
u32 picker_match_positions(ByteSlice label, ByteSlice query, u32* out_positions, u32 capacity);
