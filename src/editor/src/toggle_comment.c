/*
 * author: Walter Linhares
 * created: 2026-12-12
 * modified: 2026-12-31
 */
#include "toggle_comment.h"
#include "workspace_internal.h"

#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "textedit.h"
#include "selection/selection.h"
#include "syntax/language_defaults.h"
#include "text/utf8.h"

#include <assert.h>

typedef struct {
    ByteSlice prefix;
    ByteSlice language;
    bool haskell;
    bool sql;
    bool agda;
    bool fixed_fortran;
} LineComment;

typedef struct {
    const char* language;
    const char* text;
} ProtectedOpener;

static const ProtectedOpener PROTECTED_OPENERS[] = {
    { "pascal", "{$" },   { "pascal", "(*$" }, { "agda", "{-#" },
    { "haskell", "{-#" }, { "julia", "#=" },   { "fortran", "!$" },
};

/**
 * recognize a lua or cmake long bracket opener with its complete delimiter.
 *
 * @param buffer source buffer, must not be null.
 * @param start start of the candidate line.
 * @param end end of the candidate line.
 * @param language active language name.
 * @return true when the complete opening bracket delimiter is present.
 */
[[nodiscard]] static bool long_bracket_opener(
    const Buffer* buffer,
    u64 start,
    u64 end,
    ByteSlice language
) {
    const bool lua = slice_eq(language, SLICE_LIT("lua"));
    if (!lua && !slice_eq(language, SLICE_LIT("cmake"))) {
        return false;
    }
    u64 prefix_length = 2U;
    ByteSlice expected = SLICE_LIT("#[");
    if (lua) {
        prefix_length = 3U;
        expected = SLICE_LIT("--[");
    }
    if (end - start < prefix_length + 1U) {
        return false;
    }
    u8 prefix[3] = { 0 };
    if (buffer_read(buffer, start, prefix_length, prefix) != STATUS_OK) {
        return false;
    }
    if (!slice_eq(slice_from_parts(prefix, prefix_length), expected)) {
        return false;
    }
    u64 cursor = start + prefix_length;
    u8 byte = 0;
    while (cursor < end) {
        if (buffer_read(buffer, cursor, 1U, &byte) != STATUS_OK) {
            return false;
        }
        if (byte != '=') {
            return byte == '[';
        }
        cursor += 1U;
    }
    return false;
}

/** identify compiler directives and block openers that must remain intact. */
[[nodiscard]] static bool protected_opener(
    const Buffer* buffer,
    u64 start,
    u64 end,
    ByteSlice language
) {
    if (long_bracket_opener(buffer, start, end, language)) {
        return true;
    }
    u8 bytes[4] = { 0 };
    u64 amount = min_u64(sizeof(bytes), end - start);
    if (buffer_read(buffer, start, amount, bytes) != STATUS_OK) {
        return false;
    }
    ByteSlice line = slice_from_parts(bytes, amount);
    for (u32 index = 0; index < sizeof(PROTECTED_OPENERS) / sizeof(PROTECTED_OPENERS[0]);
         index += 1U) {
        const ProtectedOpener* opener = &PROTECTED_OPENERS[index];
        if (!slice_eq(language, slice_from_cstr(opener->language))) {
            continue;
        }
        if (slice_starts_with(line, slice_from_cstr(opener->text))) {
            return true;
        }
    }
    return false;
}

typedef struct {
    ByteSlice open;
    ByteSlice close;
} CommentBlock;

/**
 * finds the configured or built-in line or block comment form.
 * an existing empty configured value explicitly disables the operation.
 *
 * @param workspace active workspace, must not be null.
 * @param out_prefix receives the borrowed line prefix when available.
 * @param out_block receives the borrowed block delimiters when line comments are absent.
 * @return true when a comment form is available, otherwise false.
 */
[[nodiscard]] static bool comment_form(
    Workspace* workspace,
    ByteSlice* out_prefix,
    CommentBlock* out_block
) {
    ByteSlice language = slice_empty();
    BufferSlot* slot = ws_focused_buffer(workspace);
    const bool has_language = ws_buffer_language(workspace, slot, &language);
    const LangEntry* entry = nullptr;
    if (has_language) {
        entry = langconf_find(workspace->langconf, language);
    }
    if (entry != nullptr && langconf_has_comment(entry)) {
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
    const BuiltinLanguage* defaults = language_defaults_find(language);
    if (defaults == nullptr) {
        return false;
    }
    if (defaults->line_comment != nullptr) {
        *out_prefix = slice_from_cstr(defaults->line_comment);
        return true;
    }
    if (defaults->block_open == nullptr || defaults->block_close == nullptr) {
        return false;
    }
    out_block->open = slice_from_cstr(defaults->block_open);
    out_block->close = slice_from_cstr(defaults->block_close);
    return true;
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
        ExecStatus status = buffer_line_at(buffer, sel_start(selection), &first, &ignored_start);
        if (status != STATUS_OK) {
            return status;
        }
        u64 last = first;
        if (!sel_is_empty(selection)) {
            u64 end_line = 0;
            u64 end_start = 0;
            status = buffer_line_at(buffer, sel_end(selection), &end_line, &end_start);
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
 * classify the next Agda or Haskell operator character without splitting UTF-8.
 *
 * @param buffer source buffer, must not be null.
 * @param position first byte after the comment marker.
 * @param end logical line end.
 * @param out_symbol receives whether the character is an operator symbol.
 * @return success or a buffer read error.
 */
[[nodiscard]] static ExecStatus haskell_symbol(
    const Buffer* buffer,
    u64 position,
    u64 end,
    bool* out_symbol
) {
    *out_symbol = false;
    u8 bytes[4] = { 0 };
    u64 count = min_u64(sizeof(bytes), end - position);
    ExecStatus status = buffer_read(buffer, position, count, bytes);
    if (status != STATUS_OK) {
        return status;
    }
    TextToken token = { 0 };
    if (!utf8_decode_next(slice_from_parts(bytes, count), 0U, &token) || token.is_raw_byte) {
        return STATUS_OK;
    }
    u32 codepoint = token.codepoint;
    if (codepoint > 0x7fU) {
        *out_symbol = true;
        return STATUS_OK;
    }
    ByteSlice symbols = SLICE_LIT("!#$%&*+./<=>?@\\^|-~:");
    for (u64 index = 0; index < symbols.len; index += 1U) {
        if (codepoint == symbols.ptr[index]) {
            *out_symbol = true;
            break;
        }
    }
    return STATUS_OK;
}

/** test whether the dashes before position belong to an Agda name such as "-->". */
[[nodiscard]] static ExecStatus agda_symbol(
    const Buffer* buffer,
    u64 position,
    u64 end,
    bool* out_symbol
) {
    *out_symbol = false;
    for (u64 cursor = position; cursor < end; cursor += 1U) {
        u8 next = 0;
        ExecStatus status = buffer_read(buffer, cursor, 1U, &next);
        if (status != STATUS_OK) {
            return status;
        }
        if (next != '-') {
            *out_symbol = language_agda_name(next);
            return STATUS_OK;
        }
    }
    return STATUS_OK;
}

/**
 * checks whether a line begins with the prefix at its first nonblank byte.
 *
 * @param buffer source buffer, must not be null.
 * @param position first nonblank byte.
 * @param end line end excluding its newline.
 * @param rule active comment settings.
 * @param out_match receives true when the prefix is present.
 * @return success or a buffer read error.
 */
[[nodiscard]] static ExecStatus line_commented(
    const Buffer* buffer,
    u64 position,
    u64 end,
    LineComment rule,
    bool* out_match
) {
    *out_match = false;
    if (end - position < rule.prefix.len) {
        return STATUS_OK;
    }
    u8 bytes[LANGCONF_COMMENT_MAX] = { 0 };
    ExecStatus status = buffer_read(buffer, position, rule.prefix.len, bytes);
    if (status != STATUS_OK) {
        return status;
    }
    *out_match = slice_eq(slice_from_parts(bytes, rule.prefix.len), rule.prefix);
    bool check_operator = rule.haskell || rule.agda || rule.sql;
    if (!*out_match || !check_operator) {
        return STATUS_OK;
    }
    if (!slice_eq(rule.prefix, SLICE_LIT("--"))) {
        return STATUS_OK;
    }
    if (end - position < rule.prefix.len) {
        return STATUS_OK;
    }
    if (rule.sql) {
        if (end - position == rule.prefix.len) {
            *out_match = true;
            return STATUS_OK;
        }
        u8 next = 0;
        status = buffer_read(buffer, position + rule.prefix.len, 1U, &next);
        if (status != STATUS_OK) {
            return status;
        }
        *out_match = next == ' ' || next == '\t' || next == '\r';
        return STATUS_OK;
    }
    bool symbol = false;
    if (rule.agda) {
        status = agda_symbol(buffer, position + rule.prefix.len, end, &symbol);
    } else {
        status = haskell_symbol(buffer, position + rule.prefix.len, end, &symbol);
    }
    *out_match = !symbol;
    return status;
}

/**
 * identify selected lines excluded from both toggle decisions and edits.
 *
 * @param buffer source buffer, must not be null.
 * @param start start byte of the line.
 * @param indent first nonblank byte in the line.
 * @param end content end of the line.
 * @param rule active comment settings.
 * @return true when fixed-form continuation or block-opener rules exclude the line.
 */
[[nodiscard]] static bool line_skipped(
    const Buffer* buffer,
    u64 start,
    u64 indent,
    u64 end,
    LineComment rule
) {
    ByteSlice path = buffer_file_path(buffer);
    const bool fixed_form =
        rule.fixed_fortran
        && (slice_ends_with(path, SLICE_LIT(".f")) || slice_ends_with(path, SLICE_LIT(".for")));
    return (fixed_form && indent - start == 5U)
           || protected_opener(buffer, indent, end, rule.language);
}

/**
 * stages an insertion or removal for one nonblank line using its original coordinates.
 *
 * @param buffer source buffer, must not be null.
 * @param line logical line index.
 * @param rule active comment settings.
 * @param remove true to remove a matching prefix, otherwise add one.
 * @param edits destination edit list, must not be null.
 * @return success or a buffer read, line lookup, or allocation error.
 */
[[nodiscard]] static ExecStatus stage_line(
    const Buffer* buffer,
    u64 line,
    LineComment rule,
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
    if (line_skipped(buffer, start, indent, end, rule)) {
        return STATUS_OK;
    }
    bool commented = false;
    status = line_commented(buffer, indent, end, rule, &commented);
    if (status != STATUS_OK || commented != remove) {
        return status;
    }
    if (!remove) {
        u8 insert[LANGCONF_COMMENT_MAX + 1U] = { 0 };
        core_memcpy(insert, rule.prefix.ptr, rule.prefix.len);
        insert[rule.prefix.len] = ' ';
        return tedit_push(edits, indent, indent, slice_from_parts(insert, rule.prefix.len + 1U), 0);
    }
    u64 remove_end = indent + rule.prefix.len;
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

typedef struct {
    bool wrapped;
    bool has_delimiter;
    bool invalid_content;
    bool has_content;
} BlockLineState;

typedef struct {
    u64 indent;
    u64 content_end;
    bool wrapped;
} BlockRange;

[[nodiscard]] static ExecStatus toggle_block(
    Workspace* workspace,
    BufferSlot* slot,
    View* view,
    CommentBlock block
);

/**
 * test whether a block token starts at a buffer position.
 */
[[nodiscard]] static ExecStatus token_at(
    const Buffer* buffer,
    u64 position,
    u64 end,
    ByteSlice token,
    bool* out_match
) {
    *out_match = false;
    if (token.len == 0U || end - position < token.len) {
        return STATUS_OK;
    }
    u8 bytes[LANGCONF_COMMENT_MAX] = { 0 };
    if (token.len > sizeof(bytes)) {
        return STATUS_ERR_INVALID;
    }
    ExecStatus status = buffer_read(buffer, position, token.len, bytes);
    if (status == STATUS_OK) {
        *out_match = slice_eq(slice_from_parts(bytes, token.len), token);
    }
    return status;
}

/**
 * find a block token anywhere in a line without allocating line-sized storage.
 */
[[nodiscard]] static ExecStatus token_in_line(
    const Buffer* buffer,
    u64 start,
    u64 end,
    ByteSlice token,
    bool* out_found
) {
    *out_found = false;
    for (u64 position = start; position < end; position += 1U) {
        bool found = false;
        ExecStatus status = token_at(buffer, position, end, token, &found);
        if (status != STATUS_OK || found) {
            *out_found = found;
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * reject double hyphens inside markup comment content.
 */
[[nodiscard]] static ExecStatus block_markup_safe(
    const Buffer* buffer,
    BlockRange range,
    CommentBlock block,
    bool* out_safe
) {
    *out_safe = true;
    if (!slice_eq(block.open, SLICE_LIT("<!--"))) {
        return STATUS_OK;
    }
    u64 content_start = range.indent;
    u64 content_limit = range.content_end;
    if (range.wrapped) {
        content_start += block.open.len;
        content_limit = range.content_end - block.close.len;
    }
    bool invalid_pair = false;
    ExecStatus status =
        token_in_line(buffer, content_start, content_limit, SLICE_LIT("--"), &invalid_pair);
    *out_safe = !invalid_pair;
    bool has_content = content_limit > content_start;
    if (status != STATUS_OK) {
        return status;
    }
    if (invalid_pair || !has_content) {
        return status;
    }
    bool invalid_start = false;
    status = token_at(buffer, content_start, content_limit, SLICE_LIT(">"), &invalid_start);
    bool can_check_arrow = content_limit - content_start >= 2U;
    if (status == STATUS_OK && can_check_arrow) {
        if (!invalid_start) {
            bool arrow = false;
            status = token_at(buffer, content_start, content_limit, SLICE_LIT("->"), &arrow);
            invalid_start = arrow;
        }
    }
    if (status != STATUS_OK || invalid_start) {
        *out_safe = false;
        return status;
    }
    u8 last = 0;
    status = buffer_read(buffer, content_limit - 1U, 1U, &last);
    if (status == STATUS_OK && last == '-') {
        *out_safe = false;
    }
    return status;
}

/**
 * check matching outer block tokens and reject any earlier closer.
 */
[[nodiscard]] static ExecStatus block_line_wrapped(
    const Buffer* buffer,
    u64 indent,
    u64 content_end,
    CommentBlock block,
    bool* out_wrapped
) {
    bool starts = false;
    bool ends = false;
    ExecStatus status = token_at(buffer, indent, content_end, block.open, &starts);
    if (status == STATUS_OK && content_end >= block.close.len) {
        status = token_at(buffer, content_end - block.close.len, content_end, block.close, &ends);
    }
    *out_wrapped = starts && ends;
    if (*out_wrapped && content_end - indent < block.open.len + block.close.len) {
        *out_wrapped = false;
    }
    if (status == STATUS_OK && *out_wrapped) {
        bool interior_close = false;
        status = token_in_line(
            buffer, indent + block.open.len, content_end - block.close.len, block.close,
            &interior_close
        );
        *out_wrapped = !interior_close;
    }
    return status;
}

/**
 * find the final nonblank byte in a block-comment candidate line.
 *
 * @param buffer source buffer, must not be null.
 * @param indent first nonblank byte in the line.
 * @param end line end excluding its newline.
 * @param out_end receives the content end after trailing spaces and tabs.
 * @return success or a buffer read error.
 */
[[nodiscard]] static ExecStatus block_content_end(
    const Buffer* buffer,
    u64 indent,
    u64 end,
    u64* out_end
) {
    *out_end = end;
    while (*out_end > indent) {
        u8 byte = 0;
        ExecStatus status = buffer_read(buffer, *out_end - 1U, 1U, &byte);
        if (status != STATUS_OK) {
            return status;
        }
        if (byte != ' ' && byte != '\t') {
            break;
        }
        *out_end -= 1U;
    }
    return STATUS_OK;
}

/**
 * determine whether a line is wrapped and whether it contains an unsafe closer.
 */
[[nodiscard]] static ExecStatus block_line_state(
    const Buffer* buffer,
    u64 line,
    CommentBlock block,
    BlockLineState* out_state
) {
    *out_state = (BlockLineState){ 0 };
    u64 start = 0;
    u64 end = 0;
    ExecStatus status = buffer_line_range(buffer, line, &start, &end);
    if (status == STATUS_OK) {
        status = line_content_end(buffer, start, end, &end);
    }
    if (status != STATUS_OK) {
        return status;
    }
    if (start == end) {
        return STATUS_OK;
    }
    u64 indent = 0;
    status = line_indent(buffer, start, end, &indent);
    if (status != STATUS_OK) {
        return status;
    }
    if (indent == end) {
        return STATUS_OK;
    }
    out_state->has_content = true;
    u64 content_end = end;
    status = block_content_end(buffer, indent, end, &content_end);
    if (status != STATUS_OK) {
        return status;
    }
    status = block_line_wrapped(buffer, indent, content_end, block, &out_state->wrapped);
    if (status != STATUS_OK) {
        return status;
    }
    if (out_state->wrapped) {
        bool inner_open = false;
        status = token_in_line(
            buffer, indent + block.open.len, content_end - block.close.len, block.open, &inner_open
        );
        out_state->has_delimiter = inner_open;
        if (status != STATUS_OK) {
            return status;
        }
    }
    if (!out_state->wrapped) {
        status = token_in_line(buffer, indent, end, block.close, &out_state->has_delimiter);
    }
    if (!out_state->wrapped) {
        bool has_open = false;
        status = token_in_line(buffer, indent, end, block.open, &has_open);
        out_state->has_delimiter = out_state->has_delimiter || has_open;
    }
    if (status == STATUS_OK) {
        bool safe = true;
        status = block_markup_safe(
            buffer,
            (BlockRange){
                .indent = indent,
                .content_end = content_end,
                .wrapped = out_state->wrapped,
            },
            block, &safe
        );
        out_state->invalid_content = !safe;
        out_state->has_delimiter = out_state->has_delimiter || !safe;
    }
    return status;
}

/**
 * stage reversible block wrappers for selected nonblank lines.
 */
[[nodiscard]] static ExecStatus stage_block_line(
    const Buffer* buffer,
    u64 line,
    CommentBlock block,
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
    if (start == end) {
        return STATUS_OK;
    }
    u64 indent = 0;
    status = line_indent(buffer, start, end, &indent);
    if (status != STATUS_OK) {
        return status;
    }
    if (indent == end) {
        return STATUS_OK;
    }
    u64 content_end = end;
    while (content_end > indent) {
        u8 byte = 0;
        status = buffer_read(buffer, content_end - 1U, 1U, &byte);
        bool whitespace = byte == ' ' || byte == '\t';
        if (status != STATUS_OK || !whitespace) {
            break;
        }
        content_end -= 1U;
    }
    if (status != STATUS_OK) {
        return status;
    }
    if (!remove) {
        TRY(tedit_push(edits, content_end, content_end, block.close, 0));
        return tedit_push(edits, indent, indent, block.open, 0);
    }
    TRY(tedit_push(edits, content_end - block.close.len, content_end, slice_empty(), 0));
    return tedit_push(edits, indent, indent + block.open.len, slice_empty(), 0);
}

/**
 * report whether any selected line has a complete block-comment wrapper.
 *
 * @param workspace active workspace, must not be null.
 * @param slot active buffer slot, must not be null.
 * @param view active view, must not be null.
 * @param block block delimiters used by the language.
 * @param out_wrapped receives true when a selected line is wrapped.
 * @return success or a line collection and buffer read error.
 */
[[nodiscard]] static ExecStatus selection_has_wrapped_block(
    Workspace* workspace,
    BufferSlot* slot,
    View* view,
    CommentBlock block,
    bool* out_wrapped
) {
    *out_wrapped = false;
    ByteBuffer* lines = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &lines);
    if (status == STATUS_OK) {
        status = collect_lines(slot->buf, view->sel, lines);
    }
    if (status != STATUS_OK) {
        byte_buffer_destroy(lines);
        return status;
    }
    const u64 count = byte_buffer_length(lines) / static_cast(u64, sizeof(u64));
    const u64* indexes =
        reinterpret_cast(const u64*, reinterpret_cast(const void*, byte_buffer_data(lines)));
    for (u64 index = 0; status == STATUS_OK && index < count && !*out_wrapped; index += 1U) {
        BlockLineState state = { 0 };
        status = block_line_state(slot->buf, indexes[index], block, &state);
        *out_wrapped = state.wrapped;
    }
    byte_buffer_destroy(lines);
    return status;
}

/**
 * remove a complete language block wrapper when the line form also exists.
 *
 * @param workspace active workspace, must not be null.
 * @param slot active buffer slot, must not be null.
 * @param view active view, must not be null.
 * @param language detected language name.
 * @param prefix active line-comment prefix.
 * @param out_handled receives true when a wrapped block was toggled.
 * @return success or a selection scan and edit error.
 */
[[nodiscard]] static ExecStatus toggle_existing_block(
    Workspace* workspace,
    ByteSlice language,
    ByteSlice prefix,
    bool* out_handled
) {
    *out_handled = false;
    if (prefix.len == 0U) {
        return STATUS_OK;
    }
    const BuiltinLanguage* defaults = language_defaults_find(language);
    bool has_block = false;
    CommentBlock block = { 0 };
    bool has_open = defaults != nullptr && defaults->block_open != nullptr;
    bool has_close = defaults != nullptr && defaults->block_close != nullptr;
    if (has_open && has_close) {
        block.open = slice_from_cstr(defaults->block_open);
        block.close = slice_from_cstr(defaults->block_close);
        has_block = true;
    } else if (slice_eq(language, SLICE_LIT("cmake"))) {
        block = (CommentBlock){ .open = SLICE_LIT("#[=["), .close = SLICE_LIT("]=]") };
        has_block = true;
    }
    if (!has_block) {
        return STATUS_OK;
    }
    BufferSlot* slot = ws_focused_buffer(workspace);
    View* view = ws_focused_view(workspace);
    ByteBuffer* lines = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0U, &lines);
    if (status == STATUS_OK) {
        status = collect_lines(slot->buf, view->sel, lines);
    }
    const u64 count = byte_buffer_length(lines) / static_cast(u64, sizeof(u64));
    const u64* indexes =
        reinterpret_cast(const u64*, reinterpret_cast(const void*, byte_buffer_data(lines)));
    bool directive = false;
    for (u64 index = 0; status == STATUS_OK && index < count && !directive; index += 1U) {
        u64 start = 0;
        u64 end = 0;
        u64 indent = 0;
        status = buffer_line_range(slot->buf, indexes[index], &start, &end);
        if (status == STATUS_OK) {
            status = line_content_end(slot->buf, start, end, &end);
        }
        if (status == STATUS_OK) {
            status = line_indent(slot->buf, start, end, &indent);
        }
        if (status == STATUS_OK && indent < end) {
            directive = protected_opener(slot->buf, indent, end, language);
        }
    }
    bool wrapped = false;
    if (status == STATUS_OK && !directive) {
        status = selection_has_wrapped_block(workspace, slot, view, block, &wrapped);
    }
    byte_buffer_destroy(lines);
    if (status == STATUS_OK && wrapped) {
        status = toggle_block(workspace, slot, view, block);
        *out_handled = status == STATUS_OK;
    }
    return status;
}

/**
 * toggle selected block-only comments and reject ambiguous wrapped text.
 */
[[nodiscard]] static ExecStatus toggle_block(
    Workspace* workspace,
    BufferSlot* slot,
    View* view,
    CommentBlock block
) {
    ByteBuffer* lines = nullptr;
    TextEditList edits = { 0 };
    tedit_init(&edits, workspace->allocator);
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &lines);
    if (status == STATUS_OK) {
        status = collect_lines(slot->buf, view->sel, lines);
    }
    const u64 count = byte_buffer_length(lines) / static_cast(u64, sizeof(u64));
    const u64* indexes =
        reinterpret_cast(const u64*, reinterpret_cast(const void*, byte_buffer_data(lines)));
    bool skipped_delimiter = false;
    bool skipped_invalid = false;
    if (status == STATUS_OK) {
        for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
            BlockLineState line_state = { 0 };
            status = block_line_state(slot->buf, indexes[index], block, &line_state);
            bool can_stage =
                status == STATUS_OK && line_state.has_content && !line_state.has_delimiter;
            if (can_stage) {
                status =
                    stage_block_line(slot->buf, indexes[index], block, line_state.wrapped, &edits);
            } else if (status == STATUS_OK && line_state.has_delimiter) {
                skipped_delimiter = skipped_delimiter || !line_state.invalid_content;
                skipped_invalid = skipped_invalid || line_state.invalid_content;
            }
        }
        if (status == STATUS_OK) {
            status = tedit_apply(workspace, view->buffer, &edits);
        }
        bool report_delimiter = status == STATUS_OK && skipped_delimiter;
        bool report_invalid = status == STATUS_OK && skipped_invalid;
        if (report_delimiter) {
            ws_set_message(workspace, "block comment closer already appears in selected text");
        } else if (report_invalid) {
            ws_set_message(workspace, "markup comment would close inside selected line");
        }
    }
    tedit_destroy(&edits);
    byte_buffer_destroy(lines);
    return status;
}

/**
 * apply selected line comments using the all-commented removal rule.
 *
 * @param workspace active workspace, must not be null.
 * @param slot active buffer slot, must not be null.
 * @param view active view, must not be null.
 * @param language detected language name.
 * @param prefix active line-comment prefix.
 * @return success or a line collection, buffer read, or edit error.
 */
[[nodiscard]] static ExecStatus toggle_line_comments(
    Workspace* workspace,
    BufferSlot* slot,
    View* view,
    ByteSlice language,
    ByteSlice prefix
) {
    LineComment rule = { .prefix = prefix, .language = language };
    ByteBuffer* lines = nullptr;
    TextEditList edits = { 0 };
    tedit_init(&edits, workspace->allocator);
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &lines);
    if (status == STATUS_OK) {
        status = collect_lines(slot->buf, view->sel, lines);
    }
    const u64 count = byte_buffer_length(lines) / static_cast(u64, sizeof(u64));
    const u64* indexes =
        reinterpret_cast(const u64*, reinterpret_cast(const void*, byte_buffer_data(lines)));
    bool all_commented = count > 0U;
    rule.haskell = slice_eq(language, SLICE_LIT("haskell"));
    rule.agda = slice_eq(language, SLICE_LIT("agda"));
    rule.sql = slice_eq(language, SLICE_LIT("sql"));
    rule.fixed_fortran = slice_eq(language, SLICE_LIT("fortran"));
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
        bool has_text = status == STATUS_OK && indent < end;
        if (has_text && !line_skipped(slot->buf, start, indent, end, rule)) {
            status = line_commented(slot->buf, indent, end, rule, &commented);
            all_commented = all_commented && commented;
        }
    }
    for (u64 index = 0; status == STATUS_OK && index < count; index += 1U) {
        status = stage_line(slot->buf, indexes[index], rule, all_commented, &edits);
    }
    if (status == STATUS_OK) {
        status = tedit_apply(workspace, view->buffer, &edits);
    }
    tedit_destroy(&edits);
    byte_buffer_destroy(lines);
    return status;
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
    CommentBlock block = { 0 };
    if (!comment_form(workspace, &prefix, &block)) {
        ws_set_message(workspace, "no comment form for language");
        return STATUS_OK;
    }
    BufferSlot* slot = ws_focused_buffer(workspace);
    View* view = ws_focused_view(workspace);
    ByteSlice language = slice_empty();
    static_cast(void, ws_buffer_language(workspace, slot, &language));
    bool block_handled = false;
    ExecStatus block_status = toggle_existing_block(workspace, language, prefix, &block_handled);
    if (block_status != STATUS_OK || block_handled) {
        return block_status;
    }
    if (prefix.len == 0U) {
        return toggle_block(workspace, slot, view, block);
    }
    return toggle_line_comments(workspace, slot, view, language, prefix);
}
