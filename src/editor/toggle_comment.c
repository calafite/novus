/*
 * author: Walter Linhares
 * created: 2026-12-12
 * modified: 2026-12-27
 */
#include "editor/toggle_comment.h"

#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/mem.h"
#include "core/slice.h"
#include "editor/textedit.h"
#include "selection/selection.h"

#include <assert.h>
#include <stdint.h>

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
    const LangEntry* entry = has_language ? langconf_find(workspace->langconf, language) : nullptr;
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
    if (slice_eq(language, slice_from_cstr("python"))
        || slice_eq(language, slice_from_cstr("shell"))) {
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
[[nodiscard]] static ExecStatus add_line(HeapBuf* lines, uint64_t* line_count, uint64_t line) {
    const uint64_t count = *line_count;
    const uint64_t* items = (const uint64_t*)lines->data;
    for (uint64_t index = 0; index < count; index += 1U) {
        if (items[index] == line) {
            return STATUS_OK;
        }
    }
    ExecStatus status = heap_buf_append(lines, &line, (uint64_t)sizeof(line));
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
    HeapBuf* lines
) {
    uint64_t line_count = 0;
    const Selection* items = sel_set_items(selections);
    for (uint64_t index = 0; index < sel_set_count(selections); index += 1U) {
        const Selection selection = items[index];
        uint64_t first = 0;
        uint64_t ignored_start = 0;
        ExecStatus status =
            buffer_byte_to_line(buffer, sel_start(selection), &first, &ignored_start);
        if (status != STATUS_OK) {
            return status;
        }
        uint64_t last = first;
        if (!sel_is_empty(selection)) {
            uint64_t end_line = 0;
            uint64_t end_start = 0;
            status = buffer_byte_to_line(buffer, sel_end(selection), &end_line, &end_start);
            if (status != STATUS_OK) {
                return status;
            }
            last = end_line;
            if (sel_end(selection) == end_start && last > first) {
                last -= 1U;
            }
        }
        for (uint64_t line = first; line <= last; line += 1U) {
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
    uint64_t start,
    uint64_t end,
    uint64_t* out_indent
) {
    uint64_t position = start;
    while (position < end) {
        uint8_t byte = 0;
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
    uint64_t start,
    uint64_t end,
    uint64_t* out_end
) {
    *out_end = end;
    if (end <= start || end >= buffer_total_bytes(buffer)) {
        return STATUS_OK;
    }
    uint8_t ending[2] = { 0 };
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
    uint64_t position,
    uint64_t end,
    ByteSlice prefix,
    bool* out_match
) {
    *out_match = false;
    if (end - position < prefix.len) {
        return STATUS_OK;
    }
    uint8_t bytes[LANGCONF_COMMENT_MAX] = { 0 };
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
    uint64_t line,
    ByteSlice prefix,
    bool remove,
    TextEditList* edits
) {
    uint64_t start = 0;
    uint64_t end = 0;
    ExecStatus status = buffer_line_range(buffer, line, &start, &end);
    if (status == STATUS_OK) {
        status = line_content_end(buffer, start, end, &end);
    }
    if (status != STATUS_OK) {
        return status;
    }
    uint64_t indent = 0;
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
        uint8_t insert[LANGCONF_COMMENT_MAX + 1U] = { 0 };
        core_memcpy(insert, prefix.ptr, prefix.len);
        insert[prefix.len] = ' ';
        return tedit_push(edits, indent, indent, slice_from_parts(insert, prefix.len + 1U), 0);
    }
    uint64_t remove_end = indent + prefix.len;
    if (remove_end < end) {
        uint8_t next = 0;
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
    HeapBuf lines = { 0 };
    TextEditList edits = { 0 };
    heap_buf_init(&lines);
    tedit_init(&edits);
    ExecStatus status = collect_lines(slot->buf, view->sel, &lines);
    const uint64_t count = lines.len / sizeof(uint64_t);
    const uint64_t* indexes = (const uint64_t*)lines.data;
    bool all_commented = count > 0U;
    for (uint64_t index = 0; status == STATUS_OK && index < count; index += 1U) {
        uint64_t start = 0;
        uint64_t end = 0;
        uint64_t indent = 0;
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
    for (uint64_t index = 0; status == STATUS_OK && index < count; index += 1U) {
        status = stage_line(slot->buf, indexes[index], prefix, all_commented, &edits);
    }
    if (status == STATUS_OK) {
        status = tedit_apply(workspace, view->buffer, &edits);
    }
    tedit_destroy(&edits);
    heap_buf_destroy(&lines);
    return status;
}
