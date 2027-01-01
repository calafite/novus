/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-31
 */
#include "ex.h"
#include "ex_internal.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "insert.h"
#include "keymap.h"
#include "search.h"
#include "structural.h"
#include "tree.h"
#include "lsp/feature.h"
#include "term/input.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "workspace_internal.h"

#include <assert.h>

typedef enum : u8 {
    SUBST_PATTERN = 0,
    SUBST_REPLACE,
} SubstPart;

/**
 * report whether byte is an ASCII space or horizontal tab.
 *
 * @param byte input byte to classify.
 * @return true for space or tab, false otherwise.
 */
bool ex_is_space(u8 byte) {
    if (byte == ' ') {
        return true;
    }
    return byte == '\t';
}

/**
 * parse an unsigned decimal integer strictly from all bytes of text.
 *
 * @param text input slice containing ASCII decimal digits.
 * @param out_value destination receiving the parsed value on success.
 * @return true when text is non-empty, numeric, and does not overflow u64.
 */
bool ex_parse_u64(ByteSlice text, u64* out_value) {
    if (text.len == 0) {
        return false;
    }
    u64 accum = 0;
    for (u64 index = 0; index < text.len; index += 1U) {
        u8 byte = text.ptr[index];
        if (byte < '0' || byte > '9') {
            return false;
        }
        u64 digit = static_cast(u64, byte - '0');
        if (accum > (UINT64_MAX - digit) / 10U) {
            return false;
        }
        accum = accum * 10U + digit;
    }
    *out_value = accum;
    return true;
}

/**
 * parse a boolean option value from true/on/1 or false/off/0.
 *
 * @param text input slice to decode.
 * @param out_value destination receiving the decoded boolean.
 * @return true when text matches a recognized boolean spelling.
 */
bool ex_parse_bool(ByteSlice text, bool* out_value) {
    if (slice_eq(text, SLICE_LIT("true")) || slice_eq(text, SLICE_LIT("on"))) {
        *out_value = true;
        return true;
    }
    if (slice_eq(text, SLICE_LIT("1"))) {
        *out_value = true;
        return true;
    }
    if (slice_eq(text, SLICE_LIT("false")) || slice_eq(text, SLICE_LIT("off"))) {
        *out_value = false;
        return true;
    }
    if (slice_eq(text, SLICE_LIT("0"))) {
        *out_value = false;
        return true;
    }
    return false;
}

/**
 * return the basename slice following the final slash in path.
 *
 * @param path input path slice.
 * @return slice after the last slash, or path itself when no slash exists.
 */
ByteSlice ex_path_base(ByteSlice path) {
    u64 last_slash = UINT64_MAX;
    for (u64 index = path.len; index > 0; index -= 1U) {
        if (path.ptr[index - 1U] == '/') {
            last_slash = index - 1U;
            break;
        }
    }
    if (last_slash == UINT64_MAX) {
        return path;
    }
    return slice_drop(path, last_slash + 1U);
}

/**
 * test whether haystack contains needle as a contiguous byte sequence.
 *
 * @param haystack slice to search inside.
 * @param needle target byte sequence.
 * @return true when needle appears in haystack.
 */
bool ex_slice_contains(ByteSlice haystack, ByteSlice needle) {
    if (needle.len == 0) {
        return true;
    }
    if (needle.len > haystack.len) {
        return false;
    }
    for (u64 index = 0; index + needle.len <= haystack.len; index += 1U) {
        if (slice_eq(slice_sub(haystack, index, index + needle.len), needle)) {
            return true;
        }
    }
    return false;
}

/**
 * report whether byte may act as a substitute delimiter.
 *
 * @param byte candidate delimiter byte.
 * @return true for ASCII punctuation other than backslash and whitespace.
 */
static bool is_subst_delim(u8 byte) {
    bool is_digit = byte >= '0' && byte <= '9';
    bool is_lower = byte >= 'a' && byte <= 'z';
    bool is_upper = byte >= 'A' && byte <= 'Z';
    if (is_digit || is_lower) {
        return false;
    }
    if (is_upper || ex_is_space(byte)) {
        return false;
    }
    return byte != '\\' && byte < 0x80U;
}

/**
 * detect a substitute command prefix followed by a valid delimiter byte.
 *
 * @param line command line with trailing CR already removed.
 * @param start offset of the command name inside line.
 * @param out_delim destination receiving the delimiter byte offset.
 * @return true when line starts a substitute command.
 */
bool ex_match_subst(ByteSlice line, u64 start, u64* out_delim) {
    ByteSlice rest = slice_sub(line, start, line.len);
    u64 name_len = 0;
    if (rest.len >= 10U && slice_eq(slice_take(rest, 10U), SLICE_LIT("substitute"))) {
        name_len = 10U;
    } else if (rest.len >= 1U && rest.ptr[0] == 's') {
        name_len = 1U;
    } else {
        return false;
    }
    u64 offset = start + name_len;
    while (offset < line.len && ex_is_space(line.ptr[offset])) {
        offset += 1U;
    }
    if (offset >= line.len || !is_subst_delim(line.ptr[offset])) {
        return false;
    }
    *out_delim = offset;
    return true;
}

/**
 * decode one escape sequence inside a substitute pattern or replacement field.
 *
 * @param part pattern or replacement mode.
 * @param delim active delimiter byte.
 * @param next escaped byte following backslash.
 * @param output destination buffer receiving one or two bytes.
 * @return number of bytes written into output.
 */
static u64 write_subst_escape(SubstPart part, u8 delim, u8 next, u8* output) {
    if (next == delim) {
        output[0] = delim;
        return 1U;
    }
    if (part == SUBST_REPLACE && next == 'n') {
        output[0] = '\n';
        return 1U;
    }
    if (part == SUBST_REPLACE && next == 't') {
        output[0] = '\t';
        return 1U;
    }
    if (part == SUBST_REPLACE && next == '\\') {
        output[0] = '\\';
        return 1U;
    }
    output[0] = '\\';
    output[1] = next;
    return 2U;
}

/**
 * scan one delimited component of a substitute command.
 *
 * @param line full command line slice.
 * @param start offset immediately after the previous delimiter.
 * @param delim delimiter byte terminating this component.
 * @param part pattern or replacement decoding mode.
 * @param out_slice destination receiving decoded bytes in caller buffer.
 * @return offset immediately past the closing delimiter, or line.len if unterminated.
 */
static u64 read_subst_part(
    ByteSlice line,
    u64 start,
    u8 delim,
    SubstPart part,
    MutByteSlice* out_slice
) {
    u64 cursor = start;
    u64 written = 0;
    while (cursor < line.len && line.ptr[cursor] != delim) {
        u8 byte = line.ptr[cursor];
        if (byte == '\\' && cursor + 1U < line.len) {
            u8 next = line.ptr[cursor + 1U];
            written += write_subst_escape(part, delim, next, out_slice->ptr + written);
            cursor += 2U;
            continue;
        }
        out_slice->ptr[written] = byte;
        written += 1U;
        cursor += 1U;
    }
    out_slice->len = written;
    if (cursor < line.len) {
        return cursor + 1U;
    }
    return cursor;
}

/**
 * parse the pattern, replacement, and global flag of a substitute command.
 *
 * @param workspace active workspace for error reporting.
 * @param scratch arena used to store unescaped pattern and replacement bytes.
 * @param line full command line slice.
 * @param delim_index offset of the opening delimiter byte.
 * @param out_parts destination receiving decoded substitute components.
 * @return success on success, or an invalid or OOM error.
 */
[[nodiscard]] ExecStatus ex_parse_subst(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice line,
    u64 delim_index,
    ExSubstParts* out_parts
) {
    u8 delim = line.ptr[delim_index];
    void* raw = nullptr;
    TRY(arena_alloc(scratch, 2U * line.len + 1U, 1U, &raw));
    u8* pat_bytes = raw;
    MutByteSlice pattern = { .ptr = pat_bytes, .len = 0 };
    MutByteSlice replace = { .ptr = pat_bytes + line.len, .len = 0 };
    u64 cursor = read_subst_part(line, delim_index + 1U, delim, SUBST_PATTERN, &pattern);
    cursor = read_subst_part(line, cursor, delim, SUBST_REPLACE, &replace);
    bool global = false;
    while (cursor < line.len) {
        u8 flag = line.ptr[cursor];
        if (flag == 'g') {
            global = true;
        } else if (!ex_is_space(flag)) {
            ws_set_error(workspace, "unknown substitute flag");
            return STATUS_ERR_INVALID;
        }
        cursor += 1U;
    }
    out_parts->pattern = slice_from_mut(pattern);
    out_parts->replace = slice_from_mut(replace);
    out_parts->global = global;
    return STATUS_OK;
}

/**
 * strip leading colons, comments, and CR bytes from an ex command line.
 *
 * @param line raw input line.
 * @param out_end destination receiving the trimmed exclusive end offset.
 * @return starting offset of command text, or out_end when the line is empty or a comment.
 */
u64 ex_skip_leader(ByteSlice line, u64* out_end) {
    u64 end = line.len;
    if (end > 0 && line.ptr[end - 1U] == '\r') {
        end -= 1U;
    }
    u64 cursor = 0;
    while (cursor < end && ex_is_space(line.ptr[cursor])) {
        cursor += 1U;
    }
    if (cursor < end && line.ptr[cursor] == ':') {
        cursor += 1U;
        while (cursor < end && ex_is_space(line.ptr[cursor])) {
            cursor += 1U;
        }
    }
    *out_end = end;
    if (cursor >= end || line.ptr[cursor] == '#') {
        return end;
    }
    return cursor;
}

/**
 * read the command name and optional trailing bang marker starting at offset.
 *
 * @param workspace active workspace for error reporting.
 * @param line trimmed line slice.
 * @param start offset where command name begins.
 * @param out_command destination receiving name and bang fields.
 * @param out_next destination receiving offset immediately after name and optional bang.
 * @return success on success, or STATUS_ERR_INVALID for malformed command syntax.
 */
[[nodiscard]] ExecStatus ex_read_head(
    Workspace* workspace,
    ByteSlice line,
    u64 start,
    ExCommand* out_command,
    u64* out_next
) {
    u64 cursor = start;
    while (cursor < line.len && !ex_is_space(line.ptr[cursor])) {
        if (line.ptr[cursor] == '!') {
            break;
        }
        cursor += 1U;
    }
    if (cursor == start) {
        ws_set_error(workspace, "invalid command");
        return STATUS_ERR_INVALID;
    }
    out_command->name = slice_sub(line, start, cursor);
    out_command->bang = false;
    if (cursor < line.len && line.ptr[cursor] == '!') {
        out_command->bang = true;
        cursor += 1U;
    }
    if (cursor < line.len && !ex_is_space(line.ptr[cursor])) {
        ws_set_error(workspace, "invalid command");
        return STATUS_ERR_INVALID;
    }
    *out_next = cursor;
    return STATUS_OK;
}

/**
 * decode one byte step inside a double-quoted argument token.
 *
 * @param scan active tokenizer scanner state.
 * @param output destination token byte buffer.
 * @param workspace optional workspace for strict error reporting.
 * @return success to continue, STATUS_ERR_BUSY to stop cleanly, or STATUS_ERR_INVALID.
 */
static ExecStatus scan_double_byte(ExArgScan* scan, ExTokBuf* output, Workspace* workspace) {
    u8 byte = scan->line.ptr[scan->cursor];
    if (byte == '"') {
        scan->in_double = false;
        scan->cursor += 1U;
        return STATUS_OK;
    }
    if (byte != '\\') {
        output->data[output->used] = byte;
        output->used += 1U;
        scan->cursor += 1U;
        return STATUS_OK;
    }
    if (scan->cursor + 1U >= scan->line.len) {
        if (scan->strict) {
            ws_set_error(workspace, "unclosed quote");
            return STATUS_ERR_INVALID;
        }
        scan->cursor += 1U;
        return STATUS_ERR_BUSY;
    }
    u8 escaped = scan->line.ptr[scan->cursor + 1U];
    if (escaped == 'n') {
        escaped = '\n';
    } else if (escaped == 't') {
        escaped = '\t';
    } else if (escaped == 'r') {
        escaped = '\r';
    }
    output->data[output->used] = escaped;
    output->used += 1U;
    scan->cursor += 2U;
    return STATUS_OK;
}

/**
 * decode one byte step inside an unquoted argument token.
 *
 * @param scan active tokenizer scanner state.
 * @param output destination token byte buffer.
 * @param workspace optional workspace for strict error reporting.
 * @return success to continue, STATUS_ERR_BUSY on token end, or STATUS_ERR_INVALID.
 */
static ExecStatus scan_plain_byte(ExArgScan* scan, ExTokBuf* output, Workspace* workspace) {
    u8 byte = scan->line.ptr[scan->cursor];
    if (ex_is_space(byte)) {
        return STATUS_ERR_BUSY;
    }
    if (byte == '\'') {
        scan->in_single = true;
        scan->cursor += 1U;
        return STATUS_OK;
    }
    if (byte == '"') {
        scan->in_double = true;
        scan->cursor += 1U;
        return STATUS_OK;
    }
    if (byte != '\\') {
        output->data[output->used] = byte;
        output->used += 1U;
        scan->cursor += 1U;
        return STATUS_OK;
    }
    if (scan->cursor + 1U >= scan->line.len) {
        if (scan->strict) {
            ws_set_error(workspace, "trailing backslash");
            return STATUS_ERR_INVALID;
        }
        scan->cursor += 1U;
        return STATUS_ERR_BUSY;
    }
    output->data[output->used] = scan->line.ptr[scan->cursor + 1U];
    output->used += 1U;
    scan->cursor += 2U;
    return STATUS_OK;
}

/**
 * decode one quoted or unquoted argument token into output.
 *
 * @param scan active tokenizer scanner state.
 * @param output destination token byte buffer.
 * @param workspace optional workspace for strict error reporting.
 * @param out_token destination receiving the decoded token slice.
 * @return success on success, or STATUS_ERR_INVALID for malformed quotes or escapes.
 */
ExecStatus ex_scan_arg(
    ExArgScan* scan,
    ExTokBuf* output,
    Workspace* workspace,
    ByteSlice* out_token
) {
    u64 start = output->used;
    scan->in_single = false;
    scan->in_double = false;
    while (scan->cursor < scan->line.len) {
        ExecStatus status = STATUS_OK;
        if (scan->in_single) {
            u8 byte = scan->line.ptr[scan->cursor];
            if (byte == '\'') {
                scan->in_single = false;
            } else {
                output->data[output->used] = byte;
                output->used += 1U;
            }
            scan->cursor += 1U;
        } else if (scan->in_double) {
            status = scan_double_byte(scan, output, workspace);
        } else {
            status = scan_plain_byte(scan, output, workspace);
        }
        if (status == STATUS_ERR_BUSY) {
            break;
        }
        if (status != STATUS_OK) {
            return status;
        }
    }
    bool unclosed = scan->in_single || scan->in_double;
    if (scan->strict && unclosed) {
        ws_set_error(workspace, "unclosed quote");
        return STATUS_ERR_INVALID;
    }
    *out_token = slice_from_parts(output->data + start, output->used - start);
    return STATUS_OK;
}

/**
 * tokenize command arguments respecting single quotes, double quotes, and escapes.
 *
 * @param workspace active workspace for error reporting.
 * @param scratch arena backing unescaped argument bytes.
 * @param line trimmed line slice starting after the command head.
 * @param start offset where arguments begin.
 * @param out_command command receiving populated args and arg_count fields.
 * @return success on success, or an invalid or OOM error.
 */
[[nodiscard]] ExecStatus ex_parse_args(
    Workspace* workspace,
    Arena* scratch,
    ByteSlice line,
    u64 start,
    ExCommand* out_command
) {
    void* raw = nullptr;
    TRY(arena_alloc(scratch, line.len + 1U, 1U, &raw));
    ExTokBuf output = { .data = raw, .used = 0 };
    ExArgScan scan = { .line = line, .cursor = start, .strict = true };
    bool is_map = slice_eq(out_command->name, SLICE_LIT("map"));
    while (scan.cursor < line.len) {
        while (scan.cursor < line.len && ex_is_space(line.ptr[scan.cursor])) {
            scan.cursor += 1U;
        }
        if (scan.cursor >= line.len) {
            break;
        }
        if (out_command->arg_count >= EX_MAX_ARGS) {
            ws_set_error(workspace, "too many arguments");
            return STATUS_ERR_INVALID;
        }
        bool raw_cmd = is_map && out_command->arg_count == 2U;
        if (raw_cmd && line.ptr[scan.cursor] == ':') {
            u64 tail_end = line.len;
            while (tail_end > scan.cursor && ex_is_space(line.ptr[tail_end - 1U])) {
                tail_end -= 1U;
            }
            out_command->args[out_command->arg_count] = slice_sub(line, scan.cursor, tail_end);
            out_command->arg_count += 1U;
            break;
        }
        ByteSlice token = slice_empty();
        TRY(ex_scan_arg(&scan, &output, workspace, &token));
        out_command->args[out_command->arg_count] = token;
        out_command->arg_count += 1U;
    }
    return STATUS_OK;
}
/**
 * open a command or search prompt and enter command mode, ending an insert first.
 *
 * @param workspace active editor workspace.
 * @param kind prompt variant to activate.
 * @return success on success, or an error from ending the insert.
 */
[[nodiscard]] ExecStatus ex_prompt_open(Workspace* workspace, PromptKind kind) {
    assert(workspace != nullptr);
    if (workspace->modal.mode == MODE_INSERT) {
        EditCtx context = editor_focus(workspace);
        TRY(ins_escape(&context));
    }
    ws_reset_command(workspace);
    byte_buffer_clear(workspace->prompt.text);
    workspace->prompt.cursor = 0;
    byte_buffer_clear(workspace->prompt.draft);
    workspace->prompt.hist_cursor = -1;
    workspace->prompt.edit_gen = 0;
    workspace->prompt.kind = kind;
    EditorMode return_mode = workspace->modal.mode;
    if (kind == PROMPT_COMMAND) {
        return_mode = MODE_NORMAL;
    }
    workspace->prompt.return_mode = return_mode;
    ex_reset_comp(workspace);
    byte_buffer_clear(workspace->prompt.cands);
    workspace->prompt.cand_count = 0;
    workspace->prompt.popup_hidden = false;
    workspace->modal.mode = MODE_COMMAND;
    ws_reserve_rows(workspace, 1U);
    return STATUS_OK;
}

/**
 * open the command prompt pre-populated with text and place the cursor at the end.
 *
 * @param workspace active editor workspace.
 * @param text initial bytes inserted into the prompt buffer.
 * @return success on success, or an allocation error.
 */
[[nodiscard]] ExecStatus ex_prompt_prefill(Workspace* workspace, ByteSlice text) {
    assert(workspace != nullptr);
    TRY(ex_prompt_open(workspace, PROMPT_COMMAND));
    if (text.len > 0) {
        TRY(ex_ensure_buf(&workspace->prompt.text, workspace->allocator));
        TRY(byte_buffer_append(workspace->prompt.text, text));
        workspace->prompt.cursor = narrow_u32(byte_buffer_length(workspace->prompt.text));
    }
    return STATUS_OK;
}

/**
 * close the prompt and return to its prior mode without restoring search state.
 *
 * @param workspace active editor workspace.
 */
void ex_prompt_close(Workspace* workspace) {
    assert(workspace != nullptr);
    byte_buffer_clear(workspace->prompt.text);
    workspace->prompt.cursor = 0;
    byte_buffer_clear(workspace->prompt.draft);
    workspace->prompt.hist_cursor = -1;
    ex_reset_comp(workspace);
    byte_buffer_clear(workspace->prompt.cands);
    workspace->prompt.cand_count = 0;
    workspace->modal.mode = workspace->prompt.return_mode;
    workspace->prompt.kind = PROMPT_COMMAND;
    workspace->prompt.return_mode = MODE_NORMAL;
    ws_reserve_rows(workspace, 0U);
}

/**
 * cancel the active prompt, restoring selections and scroll for search prompts.
 *
 * @param workspace active editor workspace.
 * @return success on success, or a restoration error from the search prompt owner.
 */
[[nodiscard]] ExecStatus ex_prompt_cancel(Workspace* workspace) {
    assert(workspace != nullptr);
    if (workspace->prompt.kind != PROMPT_COMMAND && !prompt_kind_is_text(workspace->prompt.kind)) {
        return search_prompt_cancel(workspace);
    }
    ex_prompt_close(workspace);
    return STATUS_OK;
}
/**
 * report whether a unicode scalar is printable outside control and surrogate ranges.
 *
 * @param codepoint unicode scalar value to test.
 * @return true when printable.
 */
static bool is_scalar_printable(u32 codepoint) {
    if (codepoint < 0x20U || codepoint > EX_MAX_SCALAR) {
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
 * report whether a key chord represents printable prompt text input.
 *
 * @param chord decoded key chord.
 * @return true for unmodified or shift-only printable codepoints.
 */
static bool is_prompt_text_key(const KeyChord* chord) {
    constexpr u8 BLOCKING_MODS = KEY_MOD_CTRL | KEY_MOD_ALT | KEY_MOD_SUPER;
    if (chord->code != KEY_CODEPOINT || (chord->mods & BLOCKING_MODS) != 0U) {
        return false;
    }
    return is_scalar_printable(chord->codepoint);
}

/**
 * insert UTF-8 bytes at the current prompt cursor offset.
 *
 * @param workspace active editor workspace.
 * @param bytes bytes to insert.
 * @return success on success, or an OOM error.
 */
static ExecStatus prompt_insert(Workspace* workspace, ByteSlice bytes) {
    TRY(ex_ensure_buf(&workspace->prompt.text, workspace->allocator));
    u64 old_len = byte_buffer_length(workspace->prompt.text);
    u32 cursor = workspace->prompt.cursor;
    TRY(byte_buffer_resize(workspace->prompt.text, old_len + bytes.len));
    u8* data = byte_buffer_mutable_data(workspace->prompt.text);
    if (cursor < old_len) {
        core_memmove(data + cursor + bytes.len, data + cursor, old_len - cursor);
    }
    if (bytes.len > 0) {
        core_memcpy(data + cursor, bytes.ptr, bytes.len);
    }
    workspace->prompt.cursor = narrow_u32(static_cast(u64, cursor) + bytes.len);
    workspace->prompt.edit_gen += 1U;
    return STATUS_OK;
}

/**
 * erase a byte span from the prompt buffer and move the cursor to start.
 *
 * @param workspace active editor workspace.
 * @param start inclusive starting byte offset.
 * @param end exclusive ending byte offset.
 */
static void prompt_erase(Workspace* workspace, u32 start, u32 end) {
    u64 length = byte_buffer_length(workspace->prompt.text);
    assert(start <= end && end <= length);
    u8* data = byte_buffer_mutable_data(workspace->prompt.text);
    if (end < length) {
        core_memmove(data + start, data + end, length - end);
    }
    [[maybe_unused]] ExecStatus status =
        byte_buffer_resize(workspace->prompt.text, length - static_cast(u64, end - start));
    assert(status == STATUS_OK);
    workspace->prompt.cursor = start;
    workspace->prompt.edit_gen += 1U;
}

/**
 * filter pasted bytes to printable UTF-8 scalars and insert them into the prompt.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @param data raw pasted byte slice.
 * @return success on success, or an OOM error.
 */
static ExecStatus paste_chunk(Workspace* workspace, Arena* frame, ByteSlice data) {
    ArenaMark mark = arena_mark(frame);
    u64 alloc_len = 1U;
    if (data.len > 0) {
        alloc_len = data.len;
    }
    void* raw = nullptr;
    ExecStatus status = arena_alloc(frame, alloc_len, 1U, &raw);
    if (status != STATUS_OK) {
        arena_rewind(frame, mark);
        return status;
    }
    u8* target = raw;
    u64 out_len = 0;
    u64 cursor = 0;
    while (cursor < data.len) {
        TextToken token = { 0 };
        if (!utf8_decode_next(data, cursor, &token)) {
            break;
        }
        cursor += token.byte_len;
        if (!token.is_raw_byte && is_scalar_printable(token.codepoint)) {
            core_memcpy(target + out_len, data.ptr + cursor - token.byte_len, token.byte_len);
            out_len += token.byte_len;
        }
    }
    if (out_len > 0) {
        status = prompt_insert(workspace, slice_from_parts(target, out_len));
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * close the rename prompt and submit the entered identifier to LSP rename.
 *
 * @param workspace active editor workspace.
 * @return status from buffer copy or lfeat_rename.
 */
static ExecStatus rename_confirm(Workspace* workspace) {
    ByteBuffer* name = nullptr;
    ExecStatus status = byte_buffer_create(workspace->allocator, 0, &name);
    if (status == STATUS_OK) {
        status = byte_buffer_append(name, byte_buffer_slice(workspace->prompt.text));
    }
    ex_prompt_close(workspace);
    if (status == STATUS_OK && byte_buffer_length(name) > 0) {
        status = lfeat_rename(workspace->lsp, byte_buffer_slice(name));
    }
    byte_buffer_destroy(name);
    return status;
}

/**
 * confirm the active non-command prompt through its owning module.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @return status from the prompt owner.
 */
static ExecStatus pattern_confirm(Workspace* workspace, Arena* frame) {
    switch (workspace->prompt.kind) {
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
        return search_prompt_confirm(workspace);
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        return structural_prompt_confirm(workspace);
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
        return filter_prompt_confirm(workspace);
    case PROMPT_RENAME:
        return rename_confirm(workspace);
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
        return tree_prompt_confirm(workspace, frame);
    case PROMPT_COMMAND:
        return STATUS_OK;
    }
    return STATUS_OK;
}

/**
 * notify the owning module after incremental text changes in a non-command prompt.
 *
 * @param workspace active editor workspace.
 * @return status from the prompt owner.
 */
static ExecStatus pattern_changed(Workspace* workspace) {
    switch (workspace->prompt.kind) {
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
        return search_prompt_changed(workspace);
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        return structural_prompt_changed(workspace);
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
    case PROMPT_COMMAND:
        return STATUS_OK;
    }
    return STATUS_OK;
}
/**
 * submit the command prompt contents to ex_exec_line after recording history.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena holding the copied command line.
 * @return success unless an out-of-memory error occurs.
 */
static ExecStatus submit_command(Workspace* workspace, Arena* frame) {
    ByteSlice command = slice_empty();
    if (byte_buffer_length(workspace->prompt.text) > 0) {
        ByteSlice src = byte_buffer_slice(workspace->prompt.text);
        TRY(arena_copy_slice(frame, src, &command));
        TRY(ex_history_push(workspace, PROMPT_COMMAND, command));
    }
    ex_prompt_close(workspace);
    if (command.len == 0) {
        return STATUS_OK;
    }
    ExecStatus status = ex_exec_line(workspace, frame, command);
    if (status == STATUS_ERR_OOM) {
        return status;
    }
    return STATUS_OK;
}

/**
 * test whether a key chord matches ctrl plus the given ASCII letter.
 *
 * @param chord key chord to inspect.
 * @param letter lowercase ASCII control key letter.
 * @return true when chord is ctrl+letter.
 */
static bool is_ctrl_key(KeyChord chord, u32 letter) {
    return chord.code == KEY_CODEPOINT && chord.mods == KEY_MOD_CTRL && chord.codepoint == letter;
}

/**
 * apply cursor movement and deletion editing chords inside the prompt line.
 *
 * @param workspace active editor workspace.
 * @param chord decoded key chord to handle.
 * @return true when chord was handled, false otherwise.
 */
static bool handle_edit_key(Workspace* workspace, KeyChord chord) {
    ByteSlice text = byte_buffer_slice(workspace->prompt.text);
    u32 cursor = workspace->prompt.cursor;
    if (chord.code == KEY_BACKSPACE || is_ctrl_key(chord, 'h')) {
        if (cursor > 0) {
            u32 prev = narrow_u32(grapheme_prev_break(text, cursor));
            prompt_erase(workspace, prev, cursor);
        }
        return true;
    }
    if (chord.code == KEY_DELETE) {
        if (cursor < text.len) {
            u32 next = narrow_u32(grapheme_next_break(text, cursor));
            prompt_erase(workspace, cursor, next);
        }
        return true;
    }
    if (chord.code == KEY_LEFT) {
        if (cursor > 0) {
            workspace->prompt.cursor = narrow_u32(grapheme_prev_break(text, cursor));
        }
        return true;
    }
    if (chord.code == KEY_RIGHT) {
        if (cursor < text.len) {
            workspace->prompt.cursor = narrow_u32(grapheme_next_break(text, cursor));
        }
        return true;
    }
    if (chord.code == KEY_HOME || is_ctrl_key(chord, 'a')) {
        workspace->prompt.cursor = 0;
        return true;
    }
    if (chord.code == KEY_END || is_ctrl_key(chord, 'e')) {
        workspace->prompt.cursor = narrow_u32(text.len);
        return true;
    }
    if (is_ctrl_key(chord, 'u')) {
        if (cursor > 0) {
            prompt_erase(workspace, 0, cursor);
        }
        return true;
    }
    if (is_ctrl_key(chord, 'w')) {
        u32 start = cursor;
        while (start > 0 && ex_is_space(text.ptr[start - 1U])) {
            start -= 1U;
        }
        while (start > 0 && !ex_is_space(text.ptr[start - 1U])) {
            start -= 1U;
        }
        if (start < cursor) {
            prompt_erase(workspace, start, cursor);
        }
        return true;
    }
    return false;
}

/**
 * handle completion, popup navigation, cancel, history, and submit keys.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @param chord decoded key chord.
 * @param out_hist_nav destination set true when history navigation occurred.
 * @param out_status destination receiving handler status when handled.
 * @return true when chord was consumed.
 */
static bool handle_action_key(
    Workspace* workspace,
    Arena* frame,
    KeyChord chord,
    bool* out_hist_nav,
    ExecStatus* out_status
) {
    bool is_cmd = workspace->prompt.kind == PROMPT_COMMAND;
    bool tab_mods = chord.mods == 0 || chord.mods == KEY_MOD_SHIFT;
    bool is_tab = is_cmd && chord.code == KEY_TAB;
    if (is_tab && tab_mods) {
        *out_status = ex_prompt_comp(workspace, frame, (chord.mods & KEY_MOD_SHIFT) != 0U);
        return true;
    }
    bool shown = ex_popup_visible(workspace);
    bool ctrl_n = is_ctrl_key(chord, 'n');
    bool ctrl_p = is_ctrl_key(chord, 'p');
    bool nav_key = ctrl_n || ctrl_p;
    if (ex_popup_enabled(workspace) && nav_key) {
        *out_status = ex_prompt_mark(workspace, ctrl_p);
        return true;
    }
    bool can_accept = shown && chord.code == KEY_ENTER;
    bool highlight_only = workspace->prompt.completing && !workspace->prompt.filled;
    if (can_accept && highlight_only) {
        *out_status = ex_accept_mark(workspace, frame);
        return true;
    }
    if (shown && chord.code == KEY_ESC) {
        ex_reset_comp(workspace);
        workspace->prompt.popup_hidden = true;
        *out_status = STATUS_OK;
        return true;
    }
    ex_reset_comp(workspace);
    if (chord.code == KEY_ESC || is_ctrl_key(chord, 'c')) {
        *out_status = ex_prompt_cancel(workspace);
        return true;
    }
    bool up_or_down = chord.code == KEY_UP || chord.code == KEY_DOWN;
    if (up_or_down && chord.mods == 0) {
        *out_hist_nav = true;
        *out_status = ex_history_step(workspace, chord.code == KEY_UP);
        return true;
    }
    if (chord.code == KEY_ENTER) {
        if (!is_cmd) {
            ExecStatus status = STATUS_OK;
            if (byte_buffer_length(workspace->prompt.text) > 0) {
                ByteSlice entry = byte_buffer_slice(workspace->prompt.text);
                status = ex_history_push(workspace, workspace->prompt.kind, entry);
            }
            if (status == STATUS_OK) {
                status = pattern_confirm(workspace, frame);
            }
            *out_status = status;
            return true;
        }
        *out_status = submit_command(workspace, frame);
        return true;
    }
    return false;
}

/**
 * dispatch one prompt input event before popup refresh and search update.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @param event incoming input event.
 * @param out_hist_nav destination set true when history navigation occurred.
 * @return success on success, or an allocation or handler error.
 */
static ExecStatus handle_input(
    Workspace* workspace,
    Arena* frame,
    const InputEvent* event,
    bool* out_hist_nav
) {
    *out_hist_nav = false;
    if (event->kind == INPUT_EVENT_PASTE_CHUNK) {
        ex_reset_comp(workspace);
        return paste_chunk(workspace, frame, event->as.data.bytes);
    }
    if (event->kind != INPUT_EVENT_KEY) {
        return STATUS_OK;
    }
    if (workspace->prompt.kind == PROMPT_TREE_DELETE) {
        return tree_delete_key(workspace, frame, event);
    }
    KeyChord chord = keymap_chord_from_event(event);
    ExecStatus status = STATUS_OK;
    if (handle_action_key(workspace, frame, chord, out_hist_nav, &status)) {
        return status;
    }
    if (handle_edit_key(workspace, chord)) {
        return STATUS_OK;
    }
    if (is_prompt_text_key(&chord)) {
        u8 bytes[4];
        u8 count = utf8_encode(chord.codepoint, bytes);
        return prompt_insert(workspace, slice_from_parts(bytes, count));
    }
    return STATUS_OK;
}

/**
 * process one key or paste event for the active prompt and refresh completions.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena used for completion and command execution.
 * @param event incoming input event.
 * @return success on success, or an allocation or handler error.
 */
[[nodiscard]] ExecStatus ex_prompt_key(
    Workspace* workspace,
    Arena* frame,
    const InputEvent* event
) {
    assert(workspace != nullptr);
    assert(frame != nullptr);
    assert(event != nullptr);
    u32 generation = workspace->prompt.edit_gen;
    bool hist_nav = false;
    ExecStatus status = handle_input(workspace, frame, event, &hist_nav);
    bool refresh = status == STATUS_OK && ex_popup_enabled(workspace);
    bool should_refresh = refresh && !workspace->prompt.completing;
    if (should_refresh && !hist_nav) {
        bool unchanged = workspace->prompt.edit_gen == generation;
        workspace->prompt.popup_hidden = workspace->prompt.popup_hidden && unchanged;
        status = ex_cache_refresh(workspace, frame);
    }
    bool searching =
        workspace->modal.mode == MODE_COMMAND && workspace->prompt.kind != PROMPT_COMMAND;
    bool edited = searching && workspace->prompt.edit_gen != generation;
    if (status == STATUS_OK && edited) {
        return pattern_changed(workspace);
    }
    return status;
}
