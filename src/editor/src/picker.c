/*
 * author: Walter Linhares
 * created: 2026-11-06
 * modified: 2026-12-28
 */
#include "picker.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar_install.h"
#include "grep.h"
#include "keyhelp.h"
#include "keymap.h"
#include "lsp_cmd.h"
#include "msgbuf.h"
#include "lsp/feature.h"
#include "picker_internal.h"
#include "picker_preview.h"
#include "script_bridge.h"
#include "term/input.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "workspace_internal.h"

#include <assert.h>

static constexpr u32 MAX_SCALAR = 0x10FFFFU;

/**
 * return true when byte is an ASCII space or horizontal tab.
 *
 * @param byte input byte to classify.
 * @return true for space or tab, false otherwise.
 */
static bool is_space_byte(u8 byte) {
    if (byte == ' ') {
        return true;
    }
    return byte == '\t';
}

/**
 * return true when codepoint is a printable Unicode scalar outside C0, C1, and surrogate ranges.
 *
 * @param codepoint decoded Unicode codepoint to classify.
 * @return true for printable scalar values, false otherwise.
 */
static bool is_scalar_printable(u32 codepoint) {
    if (codepoint < 0x20U) {
        return false;
    }
    if (codepoint > MAX_SCALAR) {
        return false;
    }
    if (codepoint >= 0x7FU && codepoint <= 0x9FU) {
        return false;
    }
    if (codepoint >= 0xD800U && codepoint <= 0xDFFFU) {
        return false;
    }
    return true;
}

/**
 * return true when chord represents an unmodified printable codepoint for query entry.
 *
 * @param chord key chord to inspect, must not be null.
 * @return true when chord inserts text into the picker query.
 */
static bool is_picker_text_key(const KeyChord* chord) {
    constexpr u8 BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    if (chord->code != KEY_CODEPOINT) {
        return false;
    }
    if ((chord->mods & BLOCKING_MODS) != 0) {
        return false;
    }
    return is_scalar_printable(chord->codepoint);
}

/**
 * clear query text, item lists, matches, and scroll position without freeing capacity.
 *
 * @param picker picker state to reset, must not be null.
 */
static void picker_reset_contents(PickerState* picker) {
    byte_buffer_clear(picker->query);
    picker->cursor = 0;
    byte_buffer_clear(picker->strings);
    byte_buffer_clear(picker->items);
    byte_buffer_clear(picker->matches);
    picker->selected = 0;
    picker->scroll_top = 0;
    picker_preview_clear(picker->preview);
}

/**
 * initialize picker state buffers and selection indices to empty defaults.
 *
 * @param picker picker state to initialize, must not be null.
 * @param allocator allocator used for picker buffers.
 */
void picker_init(PickerState* picker, Allocator allocator) {
    assert(picker != nullptr);
    *picker = (PickerState){ .allocator = allocator };
}

/**
 * release all heap buffers owned by picker and reset its fields to zero.
 *
 * @param picker picker state to destroy, must not be null.
 */
void picker_destroy(PickerState* picker) {
    assert(picker != nullptr);
    picker_preview_destroy(picker->preview);
    byte_buffer_destroy(picker->matches);
    byte_buffer_destroy(picker->items);
    byte_buffer_destroy(picker->strings);
    byte_buffer_destroy(picker->query);
    *picker = (PickerState){ 0 };
}

/**
 * clear and cancel any pending script picker callback without re-entering close.
 *
 * @param workspace active workspace owning the picker, must not be null.
 */
static void cancel_script_cb(Workspace* workspace) {
    u32 cb = workspace->picker.script_cb;
    if (cb == 0U) {
        return;
    }
    workspace->picker.script_cb = 0U;
    script_bridge_pick_cancel(workspace, cb);
}

/**
 * clear picker contents and return the workspace to normal mode.
 *
 * @param workspace active workspace owning the picker, must not be null.
 */
void picker_close(Workspace* workspace) {
    assert(workspace != nullptr);
    cancel_script_cb(workspace);
    grep_cancel(workspace);
    picker_preview_destroy(workspace->picker.preview);
    workspace->picker.preview = nullptr;
    picker_reset_contents(&workspace->picker);
    workspace->modal.mode = MODE_NORMAL;
}

/**
 * return the total number of unfiltered items stored in picker.
 *
 * @param picker picker state to inspect, must not be null.
 * @return number of PickerItem entries currently stored.
 */
u32 picker_item_count(const PickerState* picker) {
    assert(picker != nullptr);
    return narrow_u32(byte_buffer_length(picker->items) / static_cast(u64, sizeof(PickerItem)));
}

/**
 * return the number of items matching the current query.
 *
 * @param picker picker state to inspect, must not be null.
 * @return number of PickerMatch entries currently stored.
 */
u32 picker_match_count(const PickerState* picker) {
    assert(picker != nullptr);
    return narrow_u32(byte_buffer_length(picker->matches) / static_cast(u64, sizeof(PickerMatch)));
}

/**
 * return a read-only pointer to the item at index in the unfiltered list.
 *
 * caller must ensure index is strictly less than picker_item_count(picker).
 *
 * @param picker picker state to inspect, must not be null.
 * @param index zero-based item index.
 * @return pointer to the requested PickerItem.
 */
const PickerItem* picker_item_at(const PickerState* picker, u32 index) {
    assert(picker != nullptr);
    assert(index < picker_item_count(picker));
    return &reinterpret_cast(const PickerItem*, byte_buffer_data(picker->items))[index];
}

/**
 * return a read-only pointer to the match record at index in the filtered list.
 *
 * caller must ensure index is strictly less than picker_match_count(picker).
 *
 * @param picker picker state to inspect, must not be null.
 * @param index zero-based match index.
 * @return pointer to the requested PickerMatch.
 */
const PickerMatch* picker_match_at(const PickerState* picker, u32 index) {
    assert(picker != nullptr);
    assert(index < picker_match_count(picker));
    return &reinterpret_cast(const PickerMatch*, byte_buffer_data(picker->matches))[index];
}

/**
 * return a byte slice viewing the label text of item inside picker's string buffer.
 *
 * @param picker picker state owning the string buffer, must not be null.
 * @param item item record belonging to picker, must not be null.
 * @return byte slice referencing item's label bytes.
 */
ByteSlice picker_item_label(const PickerState* picker, const PickerItem* item) {
    assert(picker != nullptr);
    assert(item != nullptr);
    if (item->label_len == 0U) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(picker->strings) + item->label_off, item->label_len);
}

/**
 * return a byte slice viewing the path text of item inside picker's string buffer.
 *
 * @param picker picker state owning the string buffer, must not be null.
 * @param item item record belonging to picker, must not be null.
 * @return byte slice referencing item's path bytes.
 */
ByteSlice picker_item_path(const PickerState* picker, const PickerItem* item) {
    assert(picker != nullptr);
    assert(item != nullptr);
    if (item->path_len == 0U) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(picker->strings) + item->path_off, item->path_len);
}

/**
 * return a byte slice viewing the optional value text of item inside picker's string buffer.
 *
 * @param picker picker state owning the string buffer, must not be null.
 * @param item item record belonging to picker, must not be null.
 * @return byte slice referencing item's value bytes, or empty when absent.
 */
ByteSlice picker_item_value(const PickerState* picker, const PickerItem* item) {
    assert(picker != nullptr);
    assert(item != nullptr);
    if (item->value_len == 0U) {
        return slice_empty();
    }
    return slice_from_parts(byte_buffer_data(picker->strings) + item->value_off, item->value_len);
}

/**
 * compute how many list rows fit inside the picker box for the terminal size.
 *
 * @param term_rows terminal height in rows.
 * @param term_cols terminal width in columns.
 * @return number of visible list rows, or zero when either dimension is zero.
 */
u32 picker_visible_rows(u16 term_rows, u16 term_cols) {
    if (term_rows == 0U || term_cols == 0U) {
        return 0U;
    }
    if (term_rows < 5U || term_cols < 12U) {
        return static_cast(u32, term_rows) - 1U;
    }
    u32 box_h = max_u32(5U, min_u32(term_rows, (static_cast(u32, term_rows) * 4U) / 5U));
    return box_h - 4U;
}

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
) {
    assert(strings != nullptr);
    assert(items != nullptr);
    assert(spec != nullptr);
    if (spec->label.len > UINT32_MAX || spec->path.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    if (spec->value.len > UINT32_MAX) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 strings_len = byte_buffer_length(strings);
    if (strings_len > static_cast(u64, UINT32_MAX) - spec->label.len) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 after_label = strings_len + spec->label.len;
    if (after_label > static_cast(u64, UINT32_MAX) - spec->path.len) {
        return STATUS_ERR_OVERFLOW;
    }
    u64 after_path = after_label + spec->path.len;
    if (after_path > static_cast(u64, UINT32_MAX) - spec->value.len) {
        return STATUS_ERR_OVERFLOW;
    }
    PickerItem item = {
        .label_off = narrow_u32(strings_len),
        .label_len = narrow_u32(spec->label.len),
        .path_off = narrow_u32(after_label),
        .path_len = narrow_u32(spec->path.len),
        .value_off = narrow_u32(after_path),
        .value_len = narrow_u32(spec->value.len),
        .buffer_id = spec->buffer_id,
        .pos = spec->position,
        .line = spec->line,
    };
    TRY(byte_buffer_append(strings, spec->label));
    TRY(byte_buffer_append(strings, spec->path));
    TRY(byte_buffer_append(strings, spec->value));
    return picker_append_raw(items, &item, static_cast(u64, sizeof(item)));
}

/**
 * open a picker over caller-built buffers and transfer ownership of both buffers to workspace.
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
) {
    assert(workspace != nullptr);
    assert(strings != nullptr);
    assert(items != nullptr);
    cancel_script_cb(workspace);
    picker_reset_contents(&workspace->picker);
    byte_buffer_destroy(workspace->picker.strings);
    byte_buffer_destroy(workspace->picker.items);
    workspace->picker.strings = *strings;
    workspace->picker.items = *items;
    *strings = nullptr;
    *items = nullptr;
    workspace->picker.kind = kind;
    workspace->modal.mode = MODE_PICKER;
    ExecStatus status = picker_refilter(&workspace->picker);
    if (status != STATUS_OK) {
        picker_close(workspace);
    }
    return status;
}

/**
 * open a script-backed picker transferring ownership of strings and items to workspace.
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
) {
    assert(workspace != nullptr);
    TRY(picker_open_list(workspace, PICKER_SCRIPT, strings, items));
    workspace->picker.script_cb = callback_id;
    return STATUS_OK;
}

/**
 * insert bytes at the picker query cursor, advance cursor, and refilter matches.
 *
 * @param picker picker state whose query is edited, must not be null.
 * @param bytes UTF-8 bytes to insert at the cursor.
 * @return success on completion, or an allocation error.
 */
static ExecStatus query_insert(PickerState* picker, ByteSlice bytes) {
    TRY(picker_ensure_buf(&picker->query, picker->allocator));
    u64 old_len = byte_buffer_length(picker->query);
    u32 cur = picker->cursor;
    TRY(byte_buffer_resize(picker->query, old_len + bytes.len));
    u8* data = byte_buffer_mutable_data(picker->query);
    if (cur < old_len) {
        core_memmove(data + cur + bytes.len, data + cur, old_len - cur);
    }
    if (bytes.len > 0) {
        core_memcpy(data + cur, bytes.ptr, bytes.len);
    }
    picker->cursor = narrow_u32(static_cast(u64, cur) + bytes.len);
    return picker_refilter(picker);
}

/**
 * delete query bytes in the half-open span [start, end), place cursor at start, and refilter.
 *
 * @param picker picker state whose query is edited, must not be null.
 * @param start inclusive starting byte offset.
 * @param end exclusive ending byte offset, must be at least start and within query length.
 * @return success on completion, or an allocation error.
 */
static ExecStatus query_erase_span(PickerState* picker, u32 start, u32 end) {
    assert(start <= end);
    u64 len = byte_buffer_length(picker->query);
    assert(end <= len);
    if (start < end) {
        u8* data = byte_buffer_mutable_data(picker->query);
        if (end < len) {
            core_memmove(data + start, data + end, len - end);
        }
        TRY(byte_buffer_resize(picker->query, len - static_cast(u64, end - start)));
    }
    picker->cursor = start;
    return picker_refilter(picker);
}

/**
 * delete the whitespace and word immediately preceding cursor in the picker query.
 *
 * @param picker picker state whose query is edited, must not be null.
 * @param text current query byte slice.
 * @param cursor current cursor byte offset within text.
 * @return success on completion, or an allocation error.
 */
static ExecStatus query_erase_prev_word(PickerState* picker, ByteSlice text, u32 cursor) {
    u32 start = cursor;
    while (start > 0 && is_space_byte(text.ptr[start - 1U])) {
        start -= 1U;
    }
    while (start > 0 && !is_space_byte(text.ptr[start - 1U])) {
        start -= 1U;
    }
    if (start < cursor) {
        return query_erase_span(picker, start, cursor);
    }
    return STATUS_OK;
}

/**
 * clamp selected index and adjust scroll_top so the selected match stays visible.
 *
 * @param workspace active workspace owning the picker and terminal size, must not be null.
 */
static void sync_scroll(Workspace* workspace) {
    PickerState* picker = &workspace->picker;
    u32 count = picker_match_count(picker);
    if (count == 0U) {
        picker->selected = 0U;
        picker->scroll_top = 0U;
        return;
    }
    if (picker->selected >= count) {
        picker->selected = count - 1U;
    }
    u32 rows =
        max_u32(picker_visible_rows(workspace->view_dims.rows, workspace->view_dims.cols), 1U);
    if (picker->selected < picker->scroll_top) {
        picker->scroll_top = picker->selected;
    } else if (picker->selected >= picker->scroll_top + rows) {
        picker->scroll_top = picker->selected - rows + 1U;
    }
}

/**
 * move the picker selection up or down by step matches, clamping at list bounds.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param down true to move toward higher indices, false to move toward zero.
 * @param step number of matches to advance.
 */
static void move_selection(Workspace* workspace, bool down, u32 step) {
    PickerState* picker = &workspace->picker;
    u32 count = picker_match_count(picker);
    if (count == 0U) {
        picker->selected = 0U;
        picker->scroll_top = 0U;
        return;
    }
    if (down) {
        picker->selected += min_u32(step, count - 1U - picker->selected);
    } else if (picker->selected > step) {
        picker->selected -= step;
    } else {
        picker->selected = 0U;
    }
    sync_scroll(workspace);
}

/**
 * accept a diagnostic picker item by optionally splitting its buffer and jumping to pos.
 *
 * @param workspace active workspace, must not be null.
 * @param item selected diagnostic item, must not be null.
 * @param open_split true to open the buffer in a split window.
 * @param kind split orientation used when open_split is true.
 * @return success on completion, or a split or jump error.
 */
static ExecStatus accept_diagnostic(
    Workspace* workspace,
    const PickerItem* item,
    bool open_split,
    SplitKind kind
) {
    BufferId buffer_id = { .raw = item->buffer_id };
    u64 position = item->pos;
    picker_close(workspace);
    if (open_split) {
        TRY(ws_split(workspace, session_focus(workspace->session), kind, buffer_id, nullptr));
    }
    return lcmd_jump_to(workspace, position);
}

/**
 * accept a grammar picker item by reporting already-loaded grammars or installing missing ones.
 *
 * @param workspace active workspace owning the grammar registry, must not be null.
 * @param frame per-frame arena passed to the grammar installer, must not be null.
 * @param item selected grammar item whose pos indexes the catalog, must not be null.
 * @return success on completion or non-fatal install error, or STATUS_ERR_OOM.
 */
static ExecStatus accept_grammar(Workspace* workspace, Arena* frame, const PickerItem* item) {
    assert(item->pos < grammar_catalog_count());
    ByteSlice name = slice_from_cstr(grammar_catalog_at(narrow_u32(item->pos))->name);
    picker_close(workspace);
    GrammarId grammar_id = grammar_find(workspace->grammars, name);
    bool have_grammar = !grammar_id_is_null(grammar_id);
    if (have_grammar && grammar_lang_is_loaded(workspace->grammars, grammar_id)) {
        MsgBuf msg = { 0 };
        msgbuf_append(&msg, name);
        msgbuf_append(&msg, SLICE_LIT(": grammar already loaded"));
        msgbuf_publish(workspace, &msg);
        return STATUS_OK;
    }
    ExecStatus status = ginst_command(workspace, frame, &name, 1U);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    return STATUS_OK;
}

/**
 * accept a location picker item by opening its path (optionally split) and jumping to pos.
 *
 * @param workspace active workspace, must not be null.
 * @param frame per-frame arena for copying the item path, must not be null.
 * @param item selected location item, must not be null.
 * @param open_split true to open the target file in a split window.
 * @param kind split orientation used when open_split is true.
 * @return success on completion or non-fatal open failure, or an OOM or jump error.
 */
static ExecStatus accept_location(
    Workspace* workspace,
    Arena* frame,
    const PickerItem* item,
    bool open_split,
    SplitKind kind
) {
    ByteSlice path = picker_item_path(&workspace->picker, item);
    u64 position = item->pos;
    ArenaMark mark = arena_mark(frame);
    ByteSlice loc_path = slice_empty();
    ExecStatus status = arena_copy_slice(frame, path, &loc_path);
    picker_close(workspace);
    if (status == STATUS_OK && loc_path.len > 0) {
        if (!open_split) {
            status = lcmd_jump_path(workspace, frame, loc_path, position);
        } else {
            BufferId buffer_id = BUFFER_NULL;
            status = ws_open_file(workspace, frame, loc_path, &buffer_id);
            if (status != STATUS_OK) {
                if (status != STATUS_ERR_OOM) {
                    ws_set_message(workspace, "open failed");
                    status = STATUS_OK;
                }
            } else {
                status = ws_split(
                    workspace, session_focus(workspace->session), kind, buffer_id, nullptr
                );
                if (status == STATUS_OK) {
                    status = lcmd_jump_to(workspace, position);
                }
            }
        }
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * compute the clamped buffer byte offset corresponding to a 1-based line and byte column.
 *
 * @param buffer open buffer containing the target document, must not be null.
 * @param line 1-based target line number.
 * @param column 1-based byte column within the line.
 * @return clamped byte offset inside buffer.
 */
[[nodiscard]] static u64 resolve_line_col_offset(const Buffer* buffer, u32 line, u32 column) {
    u64 line_count = buffer_line_count(buffer);
    if (line_count == 0U) {
        return 0U;
    }
    u64 line_idx = 0U;
    if (line > 0U) {
        line_idx = min_u64(static_cast(u64, line - 1U), line_count - 1U);
    }
    u64 line_start = 0U;
    if (buffer_line_start(buffer, line_idx, &line_start) != STATUS_OK) {
        return 0U;
    }
    u64 offset = line_start;
    if (column > 1U) {
        offset += static_cast(u64, column - 1U);
    }
    return min_u64(offset, buffer_total_bytes(buffer));
}

/**
 * accept a grep picker item by opening its path (optionally split) and jumping to (line, col).
 *
 * @param workspace active workspace, must not be null.
 * @param frame per-frame arena for copying the item path, must not be null.
 * @param item selected grep item, must not be null.
 * @param open_split true to open the target file in a split window.
 * @param kind split orientation used when open_split is true.
 * @return success on completion or non-fatal open failure, or an OOM or jump error.
 */
static ExecStatus accept_grep(
    Workspace* workspace,
    Arena* frame,
    const PickerItem* item,
    bool open_split,
    SplitKind kind
) {
    ByteSlice path = picker_item_path(&workspace->picker, item);
    u32 line = item->line;
    u32 col = item->col;
    ArenaMark mark = arena_mark(frame);
    ByteSlice path_copy = slice_empty();
    ExecStatus status = arena_copy_slice(frame, path, &path_copy);
    picker_close(workspace);
    if (status == STATUS_OK && path_copy.len > 0U) {
        BufferId buffer_id = BUFFER_NULL;
        status = ws_open_file(workspace, frame, path_copy, &buffer_id);
        if (status != STATUS_OK) {
            if (status != STATUS_ERR_OOM) {
                ws_set_message(workspace, "open failed");
                status = STATUS_OK;
            }
        } else {
            const Buffer* buf = ws_buffer_const(workspace, buffer_id)->buf;
            u64 offset = resolve_line_col_offset(buf, line, col);
            if (open_split) {
                status = ws_split(
                    workspace, session_focus(workspace->session), kind, buffer_id, nullptr
                );
                if (status == STATUS_OK) {
                    status = lcmd_jump_to(workspace, offset);
                }
            } else {
                status = lcmd_jump_buffer(workspace, buffer_id, offset);
            }
        }
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * accept a file picker item by opening its path in the current view or a new split.
 *
 * @param workspace active workspace, must not be null.
 * @param frame per-frame arena for copying the item path, must not be null.
 * @param item selected file item, must not be null.
 * @param open_split true to display the opened buffer in a split window.
 * @param kind split orientation used when open_split is true.
 * @return success on completion or non-fatal open failure, or an OOM or split error.
 */
static ExecStatus accept_file(
    Workspace* workspace,
    Arena* frame,
    const PickerItem* item,
    bool open_split,
    SplitKind kind
) {
    ByteSlice path = picker_item_path(&workspace->picker, item);
    ArenaMark mark = arena_mark(frame);
    ByteSlice path_copy = slice_empty();
    ExecStatus status = arena_copy_slice(frame, path, &path_copy);
    if (status != STATUS_OK) {
        arena_rewind(frame, mark);
        return status;
    }
    picker_close(workspace);
    BufferId buffer_id = BUFFER_NULL;
    status = ws_open_file(workspace, frame, path_copy, &buffer_id);
    arena_rewind(frame, mark);
    if (status != STATUS_OK) {
        if (status == STATUS_ERR_OOM) {
            return status;
        }
        if (status == STATUS_ERR_INVALID) {
            ws_set_message(workspace, "not a regular file");
        } else {
            ws_set_message(workspace, "open failed");
        }
        return STATUS_OK;
    }
    if (open_split) {
        return ws_split(workspace, session_focus(workspace->session), kind, buffer_id, nullptr);
    }
    return ws_show_opened(workspace, session_focus(workspace->session), buffer_id);
}

/**
 * accept a script picker item by closing the picker first, then invoking the callback.
 *
 * @param workspace active workspace, must not be null.
 * @param frame per-frame arena used to copy the selected value across picker teardown.
 * @param item selected script picker item, must not be null.
 * @return status returned by the script accept callback, or an arena copy error.
 */
static ExecStatus accept_script(Workspace* workspace, Arena* frame, const PickerItem* item) {
    PickerState* picker = &workspace->picker;
    u32 callback_id = picker->script_cb;
    picker->script_cb = 0U;
    ByteSlice value = picker_item_value(picker, item);
    if (value.len == 0U) {
        value = picker_item_label(picker, item);
    }
    ArenaMark mark = arena_mark(frame);
    ByteSlice value_copy = slice_empty();
    ExecStatus copy_status = arena_copy_slice(frame, value, &value_copy);
    picker_close(workspace);
    if (copy_status != STATUS_OK) {
        script_bridge_pick_cancel(workspace, callback_id);
        arena_rewind(frame, mark);
        return copy_status;
    }
    ExecStatus status = script_bridge_pick_accept(workspace, callback_id, value_copy);
    arena_rewind(frame, mark);
    return status;
}

/**
 * dispatch the currently selected picker item according to the active picker kind.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena passed to accept handlers, must not be null.
 * @param open_split true to open file, buffer, diagnostic, or location targets in a split.
 * @param kind split orientation used when open_split is true.
 * @return success on completion, or an error from the dispatched action.
 */
static ExecStatus accept_selection(
    Workspace* workspace,
    Arena* frame,
    bool open_split,
    SplitKind kind
) {
    PickerState* picker = &workspace->picker;
    u32 count = picker_match_count(picker);
    if (count == 0U) {
        picker_close(workspace);
        return STATUS_OK;
    }
    u32 idx = min_u32(picker->selected, count - 1U);
    const PickerMatch* match = picker_match_at(picker, idx);
    const PickerItem* item = picker_item_at(picker, match->item_idx);

    switch (picker->kind) {
    case PICKER_BUFFERS: {
        BufferId buffer_id = { .raw = item->buffer_id };
        picker_close(workspace);
        if (open_split) {
            return ws_split(workspace, session_focus(workspace->session), kind, buffer_id, nullptr);
        }
        return ws_bind_buffer(workspace, session_focus(workspace->session), buffer_id);
    }
    case PICKER_DIAGNOSTICS:
        return accept_diagnostic(workspace, item, open_split, kind);
    case PICKER_ACTIONS: {
        u64 index = item->pos;
        picker_close(workspace);
        return lfeat_action_accept(workspace->lsp, index);
    }
    case PICKER_KEYHELP: {
        KeyHelpAction act = keyhelp_item_action(picker, item);
        picker_close(workspace);
        return keyhelp_run(workspace, frame, &act);
    }
    case PICKER_GRAMMARS:
        return accept_grammar(workspace, frame, item);
    case PICKER_LOCATIONS:
        return accept_location(workspace, frame, item, open_split, kind);
    case PICKER_GREP:
        return accept_grep(workspace, frame, item, open_split, kind);
    case PICKER_FILES:
        return accept_file(workspace, frame, item, open_split, kind);
    case PICKER_SCRIPT:
        return accept_script(workspace, frame, item);
    }
    return STATUS_OK;
}

/**
 * select the match at index, and accept it like enter when accept is true.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena passed to accept handling, must not be null.
 * @param index zero-based index into the current filtered match list.
 * @param accept true to accept the clicked match immediately after selecting it.
 * @return success on completion, or an error from accept handling.
 */
[[nodiscard]] ExecStatus picker_click(Workspace* workspace, Arena* frame, u32 index, bool accept) {
    assert(workspace != nullptr);
    PickerState* picker = &workspace->picker;
    if (index >= picker_match_count(picker)) {
        return STATUS_OK;
    }
    picker->selected = index;
    sync_scroll(workspace);
    if (accept) {
        return accept_selection(workspace, frame, false, SPLIT_VERTICAL);
    }
    return STATUS_OK;
}

/**
 * shift the picker selection by one match in response to a scroll wheel event.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param down true to advance toward later matches, false to move earlier.
 */
void picker_wheel(Workspace* workspace, bool down) {
    assert(workspace != nullptr);
    move_selection(workspace, down, 1U);
}

/**
 * filter printable UTF-8 codepoints from a paste chunk and insert them into the picker query.
 *
 * @param picker picker state whose query receives pasted text, must not be null.
 * @param frame per-frame arena for temporary filtered bytes, must not be null.
 * @param data raw pasted byte slice.
 * @return success on completion, or an allocation error.
 */
static ExecStatus handle_paste_chunk(PickerState* picker, Arena* frame, ByteSlice data) {
    ArenaMark mark = arena_mark(frame);
    void* raw = nullptr;
    u64 alloc_len = max_u64(data.len, 1U);
    ExecStatus status = arena_alloc(frame, alloc_len, 1, &raw);
    if (status != STATUS_OK) {
        arena_rewind(frame, mark);
        return status;
    }
    u8* dst = static_cast(u8*, raw);
    u64 out_len = 0;
    u64 position = 0;
    while (position < data.len) {
        TextToken token = { 0 };
        if (!utf8_decode_next(data, position, &token)) {
            break;
        }
        position += token.byte_len;
        if (!token.is_raw_byte && is_scalar_printable(token.codepoint)) {
            core_memcpy(dst + out_len, data.ptr + position - token.byte_len, token.byte_len);
            out_len += token.byte_len;
        }
    }
    if (out_len > 0) {
        status = query_insert(picker, slice_from_parts(dst, out_len));
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * return true when chord matches Ctrl combined with the given ASCII codepoint.
 *
 * @param chord key chord to test.
 * @param codepoint expected lowercase ASCII key codepoint.
 * @return true for an exact Ctrl-codepoint chord.
 */
static bool is_ctrl_key(KeyChord chord, u32 codepoint) {
    if (chord.code != KEY_CODEPOINT) {
        return false;
    }
    if (chord.mods != KEY_MOD_CTRL) {
        return false;
    }
    return chord.codepoint == codepoint;
}

/**
 * return true when chord cancels and closes the picker.
 *
 * @param chord key chord to test.
 * @return true for Escape or Ctrl-c.
 */
static bool is_cancel_chord(KeyChord chord) {
    if (chord.code == KEY_ESC) {
        return true;
    }
    return is_ctrl_key(chord, 'c');
}

/**
 * return true when chord moves the picker selection downward by one row.
 *
 * @param chord key chord to test.
 * @return true for Down, Ctrl-n, or Ctrl-j.
 */
static bool is_down_chord(KeyChord chord) {
    if (chord.code == KEY_DOWN) {
        return true;
    }
    if (is_ctrl_key(chord, 'n')) {
        return true;
    }
    return is_ctrl_key(chord, 'j');
}

/**
 * return true when chord moves the picker selection upward by one row.
 *
 * @param chord key chord to test.
 * @return true for Up, Ctrl-p, or Ctrl-k.
 */
static bool is_up_chord(KeyChord chord) {
    if (chord.code == KEY_UP) {
        return true;
    }
    if (is_ctrl_key(chord, 'p')) {
        return true;
    }
    return is_ctrl_key(chord, 'k');
}

/**
 * return true when chord deletes the grapheme preceding the query cursor.
 *
 * @param chord key chord to test.
 * @return true for Backspace or Ctrl-h.
 */
static bool is_backspace_chord(KeyChord chord) {
    if (chord.code == KEY_BACKSPACE) {
        return true;
    }
    return is_ctrl_key(chord, 'h');
}

/**
 * return true when chord moves the query cursor to the beginning of the query.
 *
 * @param chord key chord to test.
 * @return true for Home or Ctrl-a.
 */
static bool is_home_chord(KeyChord chord) {
    if (chord.code == KEY_HOME) {
        return true;
    }
    return is_ctrl_key(chord, 'a');
}

/**
 * return true when chord moves the query cursor to the end of the query.
 *
 * @param chord key chord to test.
 * @return true for End or Ctrl-e.
 */
static bool is_end_chord(KeyChord chord) {
    if (chord.code == KEY_END) {
        return true;
    }
    return is_ctrl_key(chord, 'e');
}

/**
 * handle picker dismissal, acceptance, and list navigation key chords.
 *
 * @param workspace active workspace owning the picker, must not be null.
 * @param frame per-frame arena passed to accept handling, must not be null.
 * @param chord decoded key chord to inspect.
 * @param out_handled output flag set true when chord was consumed, must not be null.
 * @return success on completion, or an error from accept handling.
 */
static ExecStatus handle_nav_key(
    Workspace* workspace,
    Arena* frame,
    KeyChord chord,
    bool* out_handled
) {
    *out_handled = true;
    if (is_cancel_chord(chord)) {
        picker_close(workspace);
        return STATUS_OK;
    }
    if (chord.code == KEY_ENTER) {
        return accept_selection(workspace, frame, false, SPLIT_VERTICAL);
    }
    if (is_ctrl_key(chord, 'v')) {
        return accept_selection(workspace, frame, true, SPLIT_VERTICAL);
    }
    if (is_ctrl_key(chord, 's')) {
        return accept_selection(workspace, frame, true, SPLIT_HORIZONTAL);
    }
    if (is_down_chord(chord)) {
        move_selection(workspace, true, 1U);
        return STATUS_OK;
    }
    if (is_up_chord(chord)) {
        move_selection(workspace, false, 1U);
        return STATUS_OK;
    }
    if (chord.code == KEY_PAGE_DOWN) {
        u32 page =
            max_u32(picker_visible_rows(workspace->view_dims.rows, workspace->view_dims.cols), 1U);
        move_selection(workspace, true, page);
        return STATUS_OK;
    }
    if (chord.code == KEY_PAGE_UP) {
        u32 page =
            max_u32(picker_visible_rows(workspace->view_dims.rows, workspace->view_dims.cols), 1U);
        move_selection(workspace, false, page);
        return STATUS_OK;
    }
    *out_handled = false;
    return STATUS_OK;
}

/**
 * handle query cursor motion, deletion, and printable character entry chords.
 *
 * @param picker picker state whose query is edited, must not be null.
 * @param chord decoded key chord to inspect.
 * @return success on completion, or an allocation error during refiltering.
 */
static ExecStatus handle_edit_key(PickerState* picker, KeyChord chord) {
    ByteSlice text = byte_buffer_slice(picker->query);
    u32 cur = picker->cursor;

    if (is_backspace_chord(chord)) {
        if (cur > 0) {
            u32 prev = narrow_u32(grapheme_prev_break(text, cur));
            return query_erase_span(picker, prev, cur);
        }
        return STATUS_OK;
    }
    if (chord.code == KEY_DELETE) {
        if (cur < text.len) {
            u32 next = narrow_u32(grapheme_next_break(text, cur));
            return query_erase_span(picker, cur, next);
        }
        return STATUS_OK;
    }
    if (chord.code == KEY_LEFT) {
        if (cur > 0) {
            picker->cursor = narrow_u32(grapheme_prev_break(text, cur));
        }
        return STATUS_OK;
    }
    if (chord.code == KEY_RIGHT) {
        if (cur < text.len) {
            picker->cursor = narrow_u32(grapheme_next_break(text, cur));
        }
        return STATUS_OK;
    }
    if (is_home_chord(chord)) {
        picker->cursor = 0U;
        return STATUS_OK;
    }
    if (is_end_chord(chord)) {
        picker->cursor = narrow_u32(text.len);
        return STATUS_OK;
    }
    if (is_ctrl_key(chord, 'u')) {
        if (cur > 0) {
            return query_erase_span(picker, 0, cur);
        }
        return STATUS_OK;
    }
    if (is_ctrl_key(chord, 'w')) {
        return query_erase_prev_word(picker, text, cur);
    }
    if (is_picker_text_key(&chord)) {
        u8 bytes[4];
        u8 len = utf8_encode(chord.codepoint, bytes);
        return query_insert(picker, slice_from_parts(bytes, len));
    }
    return STATUS_OK;
}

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
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);
    assert(event != nullptr);
    bool is_grep = workspace->picker.kind == PICKER_GREP;
    if (event->kind == INPUT_EVENT_PASTE_CHUNK) {
        u64 old_len = byte_buffer_length(workspace->picker.query);
        TRY(handle_paste_chunk(&workspace->picker, frame, event->as.data.bytes));
        if (is_grep && byte_buffer_length(workspace->picker.query) != old_len) {
            return grep_restart_query(workspace, frame, byte_buffer_slice(workspace->picker.query));
        }
        return STATUS_OK;
    }
    if (event->kind != INPUT_EVENT_KEY) {
        return STATUS_OK;
    }

    KeyChord chord = keymap_chord_from_event(event);
    bool handled = false;
    TRY(handle_nav_key(workspace, frame, chord, &handled));
    if (handled) {
        return STATUS_OK;
    }
    u64 old_len = byte_buffer_length(workspace->picker.query);
    TRY(handle_edit_key(&workspace->picker, chord));
    if (is_grep && byte_buffer_length(workspace->picker.query) != old_len) {
        return grep_restart_query(workspace, frame, byte_buffer_slice(workspace->picker.query));
    }
    return STATUS_OK;
}
