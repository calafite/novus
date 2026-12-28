/*
 * author: Walter Linhares
 * created: 2026-12-12
 * modified: 2026-12-28
 */
#include "editor/toggle_comment.h"
#include "workspace_internal.h"

#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/textedit.h"
#include "selection/selection.h"

#include <assert.h>

/**
 * finds the configured or reliable built-in single-line comment prefix.
 * an existing empty configured value explicitly disables the operation.
 *
 * @param workspace active workspace, must not be null.
 * @param out_prefix receives the borrowed prefix slice.
 * @return true when a prefix is available, otherwise false.
 */
[[nodiscard]] static bool comment_prefix(Workspace* workspace, ByteSlice* out_prefix) {
    ByteSlice language = slice_empty();
    BufferSlot* slot = ws_focused_buffer(workspace);
    const bool has_language = ws_buffer_language(workspace, slot, &language);
    const LangEntry* entry = nullptr;
    if (has_language) {
        entry = langconf_find(workspace->langconf, language);
    }
    if (entry != nullptr && langconf_entry_has_comment(entry)) {
        ByteSlice prefix = langconf_entry_comment(entry);
        if (prefix.len == 0U) {
            return false;
        }
        *out_prefix = prefix;
        return true;
    }
    if (!has_language) {
        return false;
    }
    if (slice_eq(language, slice_from_cstr("c")) || slice_eq(language, slice_from_cstr("rust"))) {
        *out_prefix = slice_from_cstr("//");
        return true;
    }
    const bool is_hash_lang = slice_eq(language, slice_from_cstr("python"))
                              || slice_eq(language, slice_from_cstr("shell"));
    if (is_hash_lang) {
        *out_prefix = slice_from_cstr("#");
        return true;
    }
    return false;
}

/**
 * adds one line index to the unique selected-line list.
 *
 * @param lines line index buffer, must not be null.
 * @param line_count current number of indices, must not be null.
 * @param line index to add.
 * @return success on append or allocation failure.
 */
[[nodiscard]] static ExecStatus add_line(ByteBuffer* lines, u64* line_count, u64 line) {
    const u64 count = *line_count;
    const u64* items =
        reinterpret_cast(const u64*, reinterpret_cast(const void*, byte_buffer_data(lines)));
    for (u64 index = 0; index < count; index += 1U) {
        if (items[index] == line) {
            return STATUS_OK;
        }
    }
    ExecStatus status = byte_buffer_append(
        lines, slice_from_parts(reinterpret_cast(const u8*, &line), static_cast(u64, sizeof(line)))
    );
    if (status == STATUS_OK) {
        *line_count += 1U;
    }
    return status;
}

/**
 * collects selected logical lines while excluding an exclusive endpoint at line start.
 *
 * @param buffer source buffer, must not be null.
 * @param selections normalized selection set, must not be null.
 * @param lines destination unique line list, must not be null.
 * @return success or a line lookup or allocation error.
 */
[[nodiscard]] static ExecStatus collect_lines(
    const Buffer* buffer,
    const SelectionSet* selections,
    ByteBuffer* lines
) {
    u64 line_count = 0;
    const Selection* items = sel_set_items(selections);
    for (u64 index = 0; index < sel_set_count(selections); index += 1U) {
        const Selection selection = items[index];
        u64 first = 0;
        u64 ignored_start = 0;
        ExecStatus status =
            buffer_byte_to_line(buffer, sel_start(selection), &first, &ignored_start);
        if (status != STATUS_OK) {
            return status;
        }
        u64 last = first;
        if (!sel_is_empty(selection)) {
            u64 end_line = 0;
            u64 end_start = 0;
            status = buffer_byte_to_line(buffer, sel_end(selection), &end_line, &end_start);
            if (status != STATUS_OK) {
                return status;
            }
            last = end_line;
            if (sel_end(selection) == end_start && last > first) {
                last -= 1U;
            }
        }
        for (u64 line = first; line <= last; line += 1U) {
            status = add_line(lines, &line_count, line);
            if (status != STATUS_OK) {
                return status;
            }
        }
    }
    return STATUS_OK;
}

/**
 * finds the first nonblank byte and checks whether the line has content.
 *
 * @param buffer source buffer, must not be null.
 * @param start line start byte.
 * @param end line end excluding its newline.
 * @param out_indent receives first content byte, or end for a blank line.
 * @return success or a buffer read error.
 */
[[nodiscard]] static ExecStatus line_indent(
    const Buffer* buffer,
    u64 start,
    u64 end,
    u64* out_indent
) {
    u64 position = start;
    while (position < end) {
        u8 byte = 0;
        ExecStatus status = buffer_read(buffer, position, 1, &byte);
        if (status != STATUS_OK) {
            return status;
        }
        if (byte != ' ' && byte != '\t') {
            break;
        }
        position += 1U;
    }
    *out_indent = position;
    return STATUS_OK;
}

/**
 * excludes a carriage return only when it belongs to a CRLF line ending.
 *
 * @param buffer source buffer, must not be null.
 * @param start line start byte.
 * @param end logical line end excluding LF, must not precede start.
 * @param out_end receives the content end, excluding a CRLF terminator.
 * @return success or a buffer read error.
 */
[[nodiscard]] static ExecStatus line_content_end(
    const Buffer* buffer,
    u64 start,
    u64 end,
    u64* out_end
) {
    *out_end = end;
    if (end <= start || end >= buffer_total_bytes(buffer)) {
        return STATUS_OK;
    }
    u8 ending[2] = { 0 };
    ExecStatus status = buffer_read(buffer, end - 1U, 2, ending);
    if (status != STATUS_OK) {
        return status;
    }
    if (ending[0] == '\r' && ending[1] == '\n') {
        *out_end -= 1U;
    }
    return STATUS_OK;
}

/**
 * checks whether a line begins with the prefix at its first nonblank byte.
 *
 * @param buffer source buffer, must not be null.
 * @param position first nonblank byte.
 * @param end line end excluding its newline.
 * @param prefix active comment prefix.
 * @param out_match receives true when the prefix is present.
 * @return success or a buffer read error.
 */
[[nodiscard]] static ExecStatus line_commented(
    const Buffer* buffer,
    u64 position,
    u64 end,
    ByteSlice prefix,
    bool* out_match
) {
    *out_match = false;
    if (end - position < prefix.len) {
        return STATUS_OK;
    }
    u8 bytes[LANGCONF_COMMENT_MAX] = { 0 };
    ExecStatus status = buffer_read(buffer, position, prefix.len, bytes);
    if (status != STATUS_OK) {
        return status;
    }
    *out_match = slice_eq(slice_from_parts(bytes, prefix.len), prefix);
    return STATUS_OK;
}

/**
 * stages an insertion or removal for one nonblank line using its original coordinates.
 *
 * @param buffer source buffer, must not be null.
 * @param line logical line index.
 * @param prefix active comment prefix.
 * @param remove true to remove a matching prefix, otherwise add one.
 * @param edits destination edit list, must not be null.
 * @return success or a buffer read, line lookup, or allocation error.
 */
[[nodiscard]] static ExecStatus stage_line(
    const Buffer* buffer,
    u64 line,
    ByteSlice prefix,
    bool remove,
    TextEditList* edits
) {
    u64 start = 0;
    u64 end = 0;
    ExecStatus status = buffer_line_range(buffer, line, &start, &end);
    if (status == STATUS_OK) {
        status = line_content_end(buffer, start, end, &end);
    }
    if (status != STATUS_OK) {
        return status;
    }
    u64 indent = 0;
    status = line_indent(buffer, start, end, &indent);
    if (status != STATUS_OK || indent == end) {
        return status;
    }
    bool commented = false;
    status = line_commented(buffer, indent, end, prefix, &commented);
    if (status != STATUS_OK || commented != remove) {
        return status;
    }
    if (!remove) {
        u8 insert[LANGCONF_COMMENT_MAX + 1U] = { 0 };
        core_memcpy(insert, prefix.ptr, prefix.len);
        insert[prefix.len] = ' ';
        return tedit_push(edits, indent, indent, slice_from_parts(insert, prefix.len + 1U), 0);
    }
    u64 remove_end = indent + prefix.len;
    if (remove_end < end) {
        u8 next = 0;
        status = buffer_read(buffer, remove_end, 1, &next);
        if (status != STATUS_OK) {
            return status;
        }
        if (next == ' ') {
            remove_end += 1U;
        }
    }
    return tedit_push(edits, indent, remove_end, slice_empty(), 0);
}

/**
 * toggles selected line comments using the all-commented removal rule.
 *
 * @param workspace active workspace, must not be null.
 * @return success when edits are applied or no prefix exists, or an edit error.
 */
[[nodiscard]] ExecStatus toggle_comment(Workspace* workspace) {
    assert(workspace != nullptr);
    ByteSlice prefix = slice_empty();
    if (!comment_prefix(workspace, &prefix)) {
        ws_set_message(workspace, "no line comment prefix for language");
        return STATUS_OK;
    }
    BufferSlot* slot = ws_focused_buffer(workspace);
    View* view = ws_focused_view(workspace);
    ByteBuffer* lines = nullptr;
    TextEditList edits = { 0 };
    tedit_init(&edits);
    ExecStatus status = byte_buffer_create(allocator_heap(), 0, &lines);
    if (status == STATUS_OK) {
        status = collect_lines(slot->buf, view->sel, lines);
    }
    const u64 count = byte_buffer_length(lines) / static_cast(u64, sizeof(u64));
    const u64* indexes =
        reinterpret_cast(const u64*, reinterpret_cast(const void*, byte_buffer_data(lines)));
    bool all_commented = count > 0U;
    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        u64 start = 0;
        u64 end = 0;
        u64 indent = 0;
        bool commented = false;
        status = buffer_line_range(slot->buf, indexes[index], &start, &end);
        if (status == STATUS_OK) {
            status = line_content_end(slot->buf, start, end, &end);
        }
        if (status == STATUS_OK) {
            status = line_indent(slot->buf, start, end, &indent);
        }
        if (status == STATUS_OK && indent < end) {
            status = line_commented(slot->buf, indent, end, prefix, &commented);
            all_commented = all_commented && commented;
        }
    }
    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        status = stage_line(slot->buf, indexes[index], prefix, all_commented, &edits);
    }
    if (status == STATUS_OK) {
        status = tedit_apply(workspace, view->buffer, &edits);
    }
    tedit_destroy(&edits);
    byte_buffer_destroy(lines);
    return status;
}
