/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "editor/ex.h"
#include "ex_internal.h"

#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/keymap.h"
#include "editor/search.h"
#include "editor/structural.h"
#include "editor/tree.h"
#include "workspace_internal.h"
#include "grammar/grammar.h"
#include "lsp/feature.h"
#include "term/input.h"
#include "text/grapheme.h"
#include "text/utf8.h"

#include <assert.h>

constexpr u32 EX_CAND_CAP = 512U;
constexpr u32 EX_MAX_COMP_TOKENS = 4U;

typedef enum : u8 {
    SUBST_PATTERN = 0,
    SUBST_REPLACE,
} SubstPart;

typedef struct {
    u64 token_start;
    u8 quote_char;
} CandContext;

typedef struct {
    u8* data;
    u64 used;
} TokBuf;

typedef struct {
    ByteSlice line;
    u64 cursor;
    bool in_single;
    bool in_double;
    bool strict;
} ArgScan;

/**
 * lazily allocate a ByteBuffer using allocator when slot is null.
 *
 * @param slot pointer to the destination buffer handle, must not be null.
 * @param allocator allocator used when creating the buffer.
 * @return success on completion, or an allocation error.
 */
static ExecStatus ensure_buf(ByteBuffer** slot, Allocator allocator) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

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
static ExecStatus scan_double_byte(ArgScan* scan, TokBuf* output, Workspace* workspace) {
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
static ExecStatus scan_plain_byte(ArgScan* scan, TokBuf* output, Workspace* workspace) {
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
static ExecStatus scan_one_arg(
    ArgScan* scan,
    TokBuf* output,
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
    TokBuf output = { .data = raw, .used = 0 };
    ArgScan scan = { .line = line, .cursor = start, .strict = true };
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
        TRY(scan_one_arg(&scan, &output, workspace, &token));
        out_command->args[out_command->arg_count] = token;
        out_command->arg_count += 1U;
    }
    return STATUS_OK;
}

/**
 * clear active completion cycling state without erasing the prompt text.
 *
 * @param workspace active editor workspace.
 */
static void reset_completion(Workspace* workspace) {
    workspace->prompt.completing = false;
    workspace->prompt.filled = false;
    byte_buffer_clear(workspace->prompt.seed);
    workspace->prompt.match_idx = 0;
}

/**
 * open a command or search prompt and enter command mode.
 *
 * @param workspace active editor workspace.
 * @param kind prompt variant to activate.
 * @return success on success.
 */
[[nodiscard]] ExecStatus ex_prompt_open(Workspace* workspace, PromptKind kind) {
    assert(workspace != nullptr);
    ws_reset_command(workspace);
    byte_buffer_clear(workspace->prompt.text);
    workspace->prompt.cursor = 0;
    byte_buffer_clear(workspace->prompt.draft);
    workspace->prompt.hist_cursor = -1;
    workspace->prompt.edit_gen = 0;
    workspace->prompt.kind = kind;
    EditorMode return_mode = workspace->mode;
    if (kind == PROMPT_COMMAND || workspace->mode == MODE_INSERT) {
        return_mode = MODE_NORMAL;
    }
    workspace->prompt.return_mode = return_mode;
    reset_completion(workspace);
    byte_buffer_clear(workspace->prompt.cands);
    workspace->prompt.cand_count = 0;
    workspace->prompt.popup_hidden = false;
    workspace->mode = MODE_COMMAND;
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
        TRY(ensure_buf(&workspace->prompt.text, workspace->allocator));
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
    reset_completion(workspace);
    byte_buffer_clear(workspace->prompt.cands);
    workspace->prompt.cand_count = 0;
    workspace->mode = workspace->prompt.return_mode;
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
 * copy one completion candidate into the candidate list when capacity remains.
 *
 * @param list destination candidate list.
 * @param arena arena backing the copied slice.
 * @param text candidate bytes to copy.
 * @return success on success or when full, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cand_push(ExCandList* list, Arena* arena, ByteSlice text) {
    if (list->count >= list->capacity) {
        return STATUS_OK;
    }
    ByteSlice copy = slice_empty();
    TRY(arena_copy_slice(arena, text, &copy));
    list->items[list->count] = copy;
    list->count += 1U;
    return STATUS_OK;
}

/**
 * concatenate three slices into one completion candidate when capacity remains.
 *
 * @param list destination candidate list.
 * @param arena arena backing the joined slice.
 * @param prefix first slice part.
 * @param middle second slice part.
 * @param suffix third slice part.
 * @return success on success or when full, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_cand_join(
    ExCandList* list,
    Arena* arena,
    ByteSlice prefix,
    ByteSlice middle,
    ByteSlice suffix
) {
    if (list->count >= list->capacity) {
        return STATUS_OK;
    }
    u64 total = prefix.len + middle.len + suffix.len;
    u64 alloc_len = 1U;
    if (total > 0) {
        alloc_len = total;
    }
    void* raw = nullptr;
    TRY(arena_alloc(arena, alloc_len, 1U, &raw));
    u8* target = raw;
    if (prefix.len > 0) {
        core_memcpy(target, prefix.ptr, prefix.len);
    }
    if (middle.len > 0) {
        core_memcpy(target + prefix.len, middle.ptr, middle.len);
    }
    if (suffix.len > 0) {
        core_memcpy(target + prefix.len + middle.len, suffix.ptr, suffix.len);
    }
    list->items[list->count] = slice_from_parts(target, total);
    list->count += 1U;
    return STATUS_OK;
}

/**
 * compare two byte slices lexicographically.
 *
 * @param left first slice.
 * @param right second slice.
 * @return negative, zero, or positive ordering value.
 */
static i32 compare_slice(ByteSlice left, ByteSlice right) {
    u64 min_len = min_u64(left.len, right.len);
    for (u64 index = 0; index < min_len; index += 1U) {
        if (left.ptr[index] != right.ptr[index]) {
            if (left.ptr[index] < right.ptr[index]) {
                return -1;
            }
            return 1;
        }
    }
    if (left.len == right.len) {
        return 0;
    }
    if (left.len < right.len) {
        return -1;
    }
    return 1;
}

/**
 * restore the max-heap invariant starting at index within items[0..end).
 *
 * @param items slice array being sorted.
 * @param start subtree root index.
 * @param end exclusive heap boundary.
 */
static void sift_down(ByteSlice* items, u32 start, u32 end) {
    u32 root = start;
    while (root * 2U + 1U < end) {
        u32 child = root * 2U + 1U;
        if (child + 1U < end && compare_slice(items[child], items[child + 1U]) < 0) {
            child += 1U;
        }
        if (compare_slice(items[root], items[child]) >= 0) {
            return;
        }
        ByteSlice swap = items[root];
        items[root] = items[child];
        items[child] = swap;
        root = child;
    }
}

/**
 * sort a slice array lexicographically in place using heapsort.
 *
 * @param items slice array to sort.
 * @param count number of entries in items.
 */
void ex_sort_slices(ByteSlice* items, u32 count) {
    if (count < 2U) {
        return;
    }
    for (u32 start = count / 2U; start > 0; start -= 1U) {
        sift_down(items, start - 1U, count);
    }
    for (u32 end = count; end > 1U; end -= 1U) {
        ByteSlice swap = items[0];
        items[0] = items[end - 1U];
        items[end - 1U] = swap;
        sift_down(items, 0, end - 1U);
    }
}

/**
 * complete filesystem path entries matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_complete_paths(const ExCompleteCtx* context) {
    ByteSlice prefix = context->prefix;
    u64 last_slash = UINT64_MAX;
    for (u64 index = prefix.len; index > 0; index -= 1U) {
        if (prefix.ptr[index - 1U] == '/') {
            last_slash = index - 1U;
            break;
        }
    }
    ByteSlice dir_part = slice_empty();
    ByteSlice open_dir = SLICE_LIT(".");
    ByteSlice name_prefix = prefix;
    if (last_slash != UINT64_MAX) {
        dir_part = slice_sub(prefix, 0, last_slash + 1U);
        if (last_slash == 0) {
            open_dir = SLICE_LIT("/");
        } else {
            open_dir = slice_sub(prefix, 0, last_slash);
        }
        name_prefix = slice_drop(prefix, last_slash + 1U);
    }
    ByteBuffer* names = nullptr;
    ByteBuffer* entries = nullptr;
    ExecStatus status = byte_buffer_create(context->workspace->allocator, 0, &names);
    if (status == STATUS_OK) {
        status = byte_buffer_create(context->workspace->allocator, 0, &entries);
    }
    if (status == STATUS_OK) {
        status = fs_list_dir(context->frame, open_dir, names, entries);
    }
    if (status == STATUS_OK) {
        u64 count = byte_buffer_length(entries) / static_cast(u64, sizeof(FsDirEntry));
        const FsDirEntry* records = reinterpret_cast(
            const FsDirEntry*, reinterpret_cast(const void*, byte_buffer_data(entries))
        );
        const u8* name_bytes = byte_buffer_data(names);
        for (u64 index = 0; index < count; index += 1U) {
            ByteSlice name =
                slice_from_parts(name_bytes + records[index].name_off, records[index].name_len);
            if (!slice_starts_with(name, name_prefix)) {
                continue;
            }
            ByteSlice suffix = slice_empty();
            if (records[index].is_dir) {
                suffix = SLICE_LIT("/");
            }
            status = ex_cand_join(context->list, context->frame, dir_part, name, suffix);
            if (status != STATUS_OK) {
                break;
            }
        }
    } else if (status != STATUS_ERR_OOM) {
        status = STATUS_OK;
    }
    byte_buffer_destroy(entries);
    byte_buffer_destroy(names);
    return status;
}

/**
 * return true when name matches a built-in selectable syntax lexer.
 *
 * @param name language name slice.
 * @return true when a built-in lexer uses name.
 */
static bool is_builtin_lexer(ByteSlice name) {
    u32 count = lexer_selectable_count();
    for (u32 index = 0; index < count; index += 1U) {
        if (slice_eq(name, lexer_name(lexer_selectable(index)))) {
            return true;
        }
    }
    return false;
}

/**
 * complete registered grammar language names matching context->prefix.
 *
 * @param context shared completion state and prefix.
 * @param syntax_only true to restrict results to loaded non-builtin grammar languages.
 * @return success on success, or an OOM error.
 */
[[nodiscard]] ExecStatus ex_complete_langs(const ExCompleteCtx* context, bool syntax_only) {
    const Workspace* workspace = context->workspace;
    for (GrammarId id = grammar_next_id(workspace->grammars, GRAMMAR_NULL); !grammar_id_is_null(id);
         id = grammar_next_id(workspace->grammars, id)) {
        ByteSlice name = grammar_lang_name(workspace->grammars, id);
        if (syntax_only) {
            bool loaded = grammar_lang_is_loaded(workspace->grammars, id);
            if (!loaded || is_builtin_lexer(name)) {
                continue;
            }
        }
        if (slice_starts_with(name, context->prefix)) {
            TRY(ex_cand_push(context->list, context->frame, name));
        }
    }
    return STATUS_OK;
}

/**
 * tokenize a completion seed up to four tokens, recording the final token start and quote.
 *
 * @param seed prompt bytes up to the cursor.
 * @param output arena-backed buffer holding decoded token bytes.
 * @param tokens output array storing up to EX_MAX_COMP_TOKENS slices.
 * @param out_ctx destination receiving token_start and quote_char.
 * @param out_total destination receiving total token count encountered.
 * @param out_trailing destination set true when seed ended with whitespace or was empty.
 * @return number of slices stored in tokens.
 */
static u32 scan_seed_tokens(
    ArgScan* scan,
    TokBuf* output,
    ByteSlice* tokens,
    CandContext* out_ctx,
    u32* out_counts
) {
    u32 stored = 0;
    u32 total = 0;
    u64 last_start = scan->cursor;
    u8 last_quote = 0;
    bool trailing = scan->cursor >= scan->line.len;
    while (scan->cursor < scan->line.len) {
        while (scan->cursor < scan->line.len && ex_is_space(scan->line.ptr[scan->cursor])) {
            scan->cursor += 1U;
        }
        if (scan->cursor >= scan->line.len) {
            trailing = true;
            break;
        }
        trailing = false;
        u64 token_start = scan->cursor;
        u8 quote = 0;
        u64 byte_start = output->used;
        bool is_map_cmd = stored >= 1U && slice_eq(tokens[0], SLICE_LIT("map"));
        bool map_rhs = is_map_cmd && total == 3U;
        if (total == 0U) {
            while (scan->cursor < scan->line.len && !ex_is_space(scan->line.ptr[scan->cursor])) {
                output->data[output->used] = scan->line.ptr[scan->cursor];
                output->used += 1U;
                scan->cursor += 1U;
            }
        } else if (map_rhs && scan->line.ptr[scan->cursor] == ':') {
            u64 rem_len = scan->line.len - scan->cursor;
            core_memcpy(output->data + output->used, scan->line.ptr + scan->cursor, rem_len);
            output->used += rem_len;
            scan->cursor = scan->line.len;
        } else {
            u8 first = scan->line.ptr[scan->cursor];
            if (first == '\'' || first == '"') {
                quote = first;
            }
            ByteSlice dummy = slice_empty();
            [[maybe_unused]] ExecStatus scan_status = scan_one_arg(scan, output, nullptr, &dummy);
        }
        last_start = token_start;
        last_quote = quote;
        if (stored < EX_MAX_COMP_TOKENS) {
            tokens[stored] = slice_from_parts(output->data + byte_start, output->used - byte_start);
            stored += 1U;
        }
        total += 1U;
    }
    out_ctx->token_start = last_start;
    out_ctx->quote_char = last_quote;
    out_counts[0] = total;
    out_counts[1] = static_cast(u32, trailing);
    return stored;
}

/**
 * gather completion candidates matching seed into list.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena for candidate storage.
 * @param seed prompt bytes up to the cursor.
 * @param out_ctx destination receiving token start and quote metadata.
 * @param list destination candidate list.
 * @return success on success, or an OOM error.
 */
static ExecStatus gather_candidates(
    const Workspace* workspace,
    Arena* frame,
    ByteSlice seed,
    CandContext* out_ctx,
    ExCandList* list
) {
    u64 start = 0;
    while (start < seed.len && ex_is_space(seed.ptr[start])) {
        start += 1U;
    }
    if (start < seed.len && seed.ptr[start] == ':') {
        start += 1U;
        while (start < seed.len && ex_is_space(seed.ptr[start])) {
            start += 1U;
        }
    }
    void* raw = nullptr;
    TRY(arena_alloc(frame, seed.len + 1U, 1U, &raw));
    ArgScan scan = { .line = seed, .cursor = start, .strict = false };
    TokBuf output = { .data = raw, .used = 0 };
    ByteSlice tokens[EX_MAX_COMP_TOKENS] = { 0 };
    u32 counts[2] = { 0 };
    u32 token_count = scan_seed_tokens(&scan, &output, tokens, out_ctx, counts);
    u32 total = counts[0];
    bool trailing = counts[1] != 0U;
    u32 token_index = 0;
    ByteSlice prefix = slice_empty();
    if (trailing) {
        token_index = total;
        out_ctx->token_start = seed.len;
        out_ctx->quote_char = 0;
    } else {
        if (total > 0) {
            token_index = total - 1U;
        }
        if (token_index < EX_MAX_COMP_TOKENS && token_index < token_count) {
            prefix = tokens[token_index];
        }
    }
    ExCompleteCtx context = {
        .workspace = workspace,
        .list = list,
        .frame = frame,
        .prefix = prefix,
    };
    if (token_index == 0) {
        return ex_cmd_complete_name(&context);
    }
    return ex_cmd_complete_arg(&context, tokens, token_count, token_index);
}

/**
 * copy prompt bytes before the cursor into the saved completion seed buffer.
 *
 * @param workspace active editor workspace.
 * @return success on success, or an OOM error.
 */
static ExecStatus capture_seed(Workspace* workspace) {
    byte_buffer_clear(workspace->prompt.seed);
    if (workspace->prompt.cursor == 0) {
        return STATUS_OK;
    }
    TRY(ensure_buf(&workspace->prompt.seed, workspace->allocator));
    return byte_buffer_append(
        workspace->prompt.seed,
        slice_from_parts(byte_buffer_data(workspace->prompt.text), workspace->prompt.cursor)
    );
}

/**
 * allocate a temporary candidate list and populate it for the saved prompt seed.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena backing candidates.
 * @param list destination candidate list.
 * @param out_ctx destination receiving token start and quote metadata.
 * @return success on success, or an OOM error.
 */
static ExecStatus gather_for_seed(
    const Workspace* workspace,
    Arena* frame,
    ExCandList* list,
    CandContext* out_ctx
) {
    void* raw = nullptr;
    TRY(arena_alloc(frame, EX_CAND_CAP * static_cast(u64, sizeof(ByteSlice)), 8U, &raw));
    *list = (ExCandList){ .items = raw, .count = 0, .capacity = EX_CAND_CAP };
    ByteSlice seed = byte_buffer_slice(workspace->prompt.seed);
    return gather_candidates(workspace, frame, seed, out_ctx, list);
}

/**
 * serialize a candidate list into the workspace prompt popup cache.
 *
 * @param workspace active editor workspace.
 * @param list gathered candidate list.
 * @param token_start byte offset where the completed token begins.
 * @return success on success, or an OOM error.
 */
static ExecStatus cache_store(Workspace* workspace, const ExCandList* list, u64 token_start) {
    byte_buffer_clear(workspace->prompt.cands);
    workspace->prompt.cand_count = 0;
    workspace->prompt.cand_token = narrow_u32(token_start);
    if (list->count > 0) {
        TRY(ensure_buf(&workspace->prompt.cands, workspace->allocator));
    }
    for (u32 index = 0; index < list->count; index += 1U) {
        u32 length = narrow_u32(list->items[index].len);
        ExecStatus status = byte_buffer_append(
            workspace->prompt.cands,
            slice_from_parts(reinterpret_cast(const u8*, &length), static_cast(u64, sizeof(length)))
        );
        if (status == STATUS_OK && length > 0) {
            status = byte_buffer_append(
                workspace->prompt.cands, slice_from_parts(list->items[index].ptr, length)
            );
        }
        if (status != STATUS_OK) {
            byte_buffer_clear(workspace->prompt.cands);
            workspace->prompt.cand_count = 0;
            return status;
        }
        workspace->prompt.cand_count += 1U;
    }
    return STATUS_OK;
}

/**
 * refresh the cached completion popup entries for the current prompt cursor.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @return success on success, or an OOM error.
 */
static ExecStatus cache_refresh(Workspace* workspace, Arena* frame) {
    TRY(capture_seed(workspace));
    ArenaMark mark = arena_mark(frame);
    ExCandList list = { 0 };
    CandContext context = { 0 };
    ExecStatus status = gather_for_seed(workspace, frame, &list, &context);
    if (status == STATUS_OK) {
        status = cache_store(workspace, &list, context.token_start);
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * report whether a candidate requires quoting inside the command prompt.
 *
 * @param text candidate bytes to inspect.
 * @return true when text contains whitespace, quotes, or backslashes.
 */
static bool needs_quotes(ByteSlice text) {
    for (u64 index = 0; index < text.len; index += 1U) {
        u8 byte = text.ptr[index];
        if (ex_is_space(byte) || byte == '"') {
            return true;
        }
        if (byte == '\'' || byte == '\\') {
            return true;
        }
    }
    return false;
}

/**
 * append a candidate slice to the prompt buffer with minimal quoting and escaping.
 *
 * @param target destination prompt text buffer.
 * @param chosen candidate bytes to insert.
 * @param open_quote quote byte already opening the token, or zero.
 * @return success on success, or an OOM error.
 */
static ExecStatus append_candidate(ByteBuffer* target, ByteSlice chosen, u8 open_quote) {
    u8 quote = open_quote;
    if (quote == 0 && needs_quotes(chosen)) {
        quote = '"';
    }
    if (quote == '\'' && slice_contains_byte(chosen, '\'')) {
        quote = '"';
    }
    if (quote == 0) {
        if (chosen.len == 0) {
            return STATUS_OK;
        }
        return byte_buffer_append(target, chosen);
    }
    TRY(byte_buffer_append(target, slice_from_parts(&quote, 1U)));
    ExecStatus status = STATUS_OK;
    if (quote == '\'') {
        if (chosen.len > 0) {
            status = byte_buffer_append(target, chosen);
        }
    } else {
        for (u64 index = 0; status == STATUS_OK && index < chosen.len; index += 1U) {
            u8 byte = chosen.ptr[index];
            if (byte == '"' || byte == '\\') {
                u8 escaped[2] = { '\\', byte };
                status = byte_buffer_append(target, slice_from_parts(escaped, 2U));
            } else if (byte == '\n') {
                status = byte_buffer_append(target, SLICE_LIT("\\n"));
            } else if (byte == '\t') {
                status = byte_buffer_append(target, SLICE_LIT("\\t"));
            } else if (byte == '\r') {
                status = byte_buffer_append(target, SLICE_LIT("\\r"));
            } else {
                status = byte_buffer_append(target, slice_from_parts(&byte, 1U));
            }
        }
    }
    bool is_dir = chosen.len > 0 && chosen.ptr[chosen.len - 1U] == '/';
    if (status == STATUS_OK && !is_dir) {
        status = byte_buffer_append(target, slice_from_parts(&quote, 1U));
    }
    return status;
}

/**
 * replace the active prompt token with candidate index while preserving trailing text.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena holding the trailing text copy.
 * @param list gathered candidate list.
 * @param context token start and quote metadata.
 * @param index candidate index to insert.
 * @return success on success, or an OOM error.
 */
static ExecStatus fill_candidate(
    Workspace* workspace,
    Arena* frame,
    const ExCandList* list,
    CandContext context,
    u32 index
) {
    ByteSlice chosen = list->items[index];
    u64 text_len = byte_buffer_length(workspace->prompt.text);
    u64 tail_len = text_len - workspace->prompt.cursor;
    ByteSlice tail = slice_empty();
    if (tail_len > 0) {
        ByteSlice src = slice_from_parts(
            byte_buffer_data(workspace->prompt.text) + workspace->prompt.cursor, tail_len
        );
        TRY(arena_copy_slice(frame, src, &tail));
    }
    TRY(ensure_buf(&workspace->prompt.text, workspace->allocator));
    TRY(byte_buffer_resize(workspace->prompt.text, context.token_start));
    TRY(append_candidate(workspace->prompt.text, chosen, context.quote_char));
    u32 new_cursor = narrow_u32(byte_buffer_length(workspace->prompt.text));
    if (tail.len > 0) {
        TRY(byte_buffer_append(workspace->prompt.text, tail));
    }
    workspace->prompt.cursor = new_cursor;
    return STATUS_OK;
}

/**
 * compute the next candidate index when cycling forward or backward.
 *
 * @param current current highlighted index.
 * @param count total number of candidates, must be nonzero.
 * @param active true when already cycling through candidates.
 * @param backward true to move backward.
 * @return wrapped candidate index.
 */
static u32 next_match_index(u32 current, u32 count, bool active, bool backward) {
    if (!active) {
        if (backward) {
            return count - 1U;
        }
        return 0;
    }
    if (backward) {
        return (current % count + count - 1U) % count;
    }
    return (current + 1U) % count;
}

/**
 * advance tab completion and insert the selected candidate into the prompt.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @param backward true for shift-tab cycling.
 * @return success on success, or an OOM error.
 */
static ExecStatus prompt_complete(Workspace* workspace, Arena* frame, bool backward) {
    bool was_active = workspace->prompt.completing;
    if (!was_active) {
        TRY(capture_seed(workspace));
        workspace->prompt.match_idx = 0;
    }
    ArenaMark mark = arena_mark(frame);
    ExCandList list = { 0 };
    CandContext context = { 0 };
    ExecStatus status = gather_for_seed(workspace, frame, &list, &context);
    if (status != STATUS_OK || list.count == 0) {
        if (!was_active) {
            reset_completion(workspace);
        }
        arena_rewind(frame, mark);
        return status;
    }
    u32 next_idx = next_match_index(workspace->prompt.match_idx, list.count, was_active, backward);
    workspace->prompt.match_idx = next_idx;
    workspace->prompt.completing = true;
    workspace->prompt.filled = true;
    workspace->prompt.popup_hidden = false;
    if (!was_active) {
        status = cache_store(workspace, &list, context.token_start);
    }
    if (status == STATUS_OK) {
        status = fill_candidate(workspace, frame, &list, context, next_idx);
    }
    arena_rewind(frame, mark);
    return status;
}

/**
 * report whether automatic completion popups are enabled for the active prompt.
 *
 * @param workspace active editor workspace.
 * @return true when command mode, command prompt, and auto_completion are active.
 */
static bool popup_enabled(const Workspace* workspace) {
    if (workspace->mode != MODE_COMMAND || workspace->prompt.kind != PROMPT_COMMAND) {
        return false;
    }
    return workspace->options.auto_completion;
}

/**
 * report whether the command prompt completion popup should be displayed.
 *
 * @param workspace active editor workspace to inspect.
 * @return true when the completion popup is visible.
 */
bool ex_popup_visible(const Workspace* workspace) {
    assert(workspace != nullptr);
    if (!popup_enabled(workspace) || workspace->prompt.cand_count == 0) {
        return false;
    }
    if (workspace->prompt.popup_hidden) {
        return false;
    }
    return byte_buffer_length(workspace->prompt.text) > 0 || workspace->prompt.completing;
}

/**
 * move the popup highlight without overwriting the prompt text yet.
 *
 * @param workspace active editor workspace.
 * @param backward true to highlight the previous candidate.
 * @return success on success, or an OOM error.
 */
static ExecStatus prompt_highlight(Workspace* workspace, bool backward) {
    u32 count = workspace->prompt.cand_count;
    if (count == 0) {
        return STATUS_OK;
    }
    bool was_active = workspace->prompt.completing;
    if (!was_active) {
        TRY(capture_seed(workspace));
        workspace->prompt.completing = true;
        workspace->prompt.filled = false;
    }
    workspace->prompt.match_idx =
        next_match_index(workspace->prompt.match_idx, count, was_active, backward);
    workspace->prompt.popup_hidden = false;
    return STATUS_OK;
}

/**
 * insert the currently highlighted popup candidate and hide the popup.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena.
 * @return success on success, or an OOM error.
 */
static ExecStatus accept_highlight(Workspace* workspace, Arena* frame) {
    ArenaMark mark = arena_mark(frame);
    ExCandList list = { 0 };
    CandContext context = { 0 };
    ExecStatus status = gather_for_seed(workspace, frame, &list, &context);
    if (status == STATUS_OK && workspace->prompt.match_idx < list.count) {
        status = fill_candidate(workspace, frame, &list, context, workspace->prompt.match_idx);
    }
    arena_rewind(frame, mark);
    reset_completion(workspace);
    workspace->prompt.popup_hidden = true;
    return status;
}

/**
 * highlight a completion popup candidate and optionally accept it into the prompt.
 *
 * @param workspace active editor workspace.
 * @param frame temporary frame arena used when accepting the candidate.
 * @param index zero-based candidate index inside the popup.
 * @param accept true to fill the candidate into the prompt as if enter were pressed.
 * @return success on success, or an allocation error.
 */
[[nodiscard]] ExecStatus ex_prompt_click(
    Workspace* workspace,
    Arena* frame,
    u32 index,
    bool accept
) {
    assert(workspace != nullptr);
    if (!ex_popup_visible(workspace) || index >= workspace->prompt.cand_count) {
        return STATUS_OK;
    }
    if (!workspace->prompt.completing) {
        TRY(capture_seed(workspace));
        workspace->prompt.completing = true;
        workspace->prompt.filled = false;
    }
    workspace->prompt.match_idx = index;
    workspace->prompt.popup_hidden = false;
    if (accept) {
        return accept_highlight(workspace, frame);
    }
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
    TRY(ensure_buf(&workspace->prompt.text, workspace->allocator));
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
 * map a prompt kind to its history ring buffer category.
 *
 * @param kind active prompt kind.
 * @param out_kind destination receiving the history category.
 * @return true when kind records history entries.
 */
static bool hist_category(PromptKind kind, PromptHistKind* out_kind) {
    switch (kind) {
    case PROMPT_COMMAND:
        *out_kind = PROMPT_HIST_COMMAND;
        return true;
    case PROMPT_SEARCH_FWD:
    case PROMPT_SEARCH_BWD:
    case PROMPT_SELECT:
    case PROMPT_SPLIT:
    case PROMPT_KEEP:
    case PROMPT_REMOVE:
        *out_kind = PROMPT_HIST_SEARCH;
        return true;
    case PROMPT_PIPE:
    case PROMPT_INSERT_OUTPUT:
    case PROMPT_APPEND_OUTPUT:
        *out_kind = PROMPT_HIST_FILTER;
        return true;
    case PROMPT_RENAME:
    case PROMPT_TREE_ADD:
    case PROMPT_TREE_RENAME:
    case PROMPT_TREE_DELETE:
        return false;
    }
    return false;
}

/**
 * append text to the prompt history ring, deduplicating consecutive matches.
 *
 * @param workspace active editor workspace.
 * @param kind prompt variant whose history ring is updated.
 * @param text entry bytes to record.
 * @return success on success, or an OOM error.
 */
static ExecStatus history_push(Workspace* workspace, PromptKind kind, ByteSlice text) {
    if (text.len == 0) {
        return STATUS_OK;
    }
    PromptHistKind category = PROMPT_HIST_COMMAND;
    if (!hist_category(kind, &category)) {
        return STATUS_OK;
    }
    PromptHistory* history = &workspace->prompt_hist[category];
    if (history->count > 0U) {
        u32 newest = (history->head + history->count - 1U) % PROMPT_HIST_CAP;
        if (slice_eq(byte_buffer_slice(history->entries[newest]), text)) {
            return STATUS_OK;
        }
    }
    u32 slot_index = 0U;
    if (history->count < PROMPT_HIST_CAP) {
        slot_index = (history->head + history->count) % PROMPT_HIST_CAP;
        history->count += 1U;
    } else {
        slot_index = history->head;
        history->head = (history->head + 1U) % PROMPT_HIST_CAP;
    }
    TRY(ensure_buf(&history->entries[slot_index], workspace->allocator));
    byte_buffer_clear(history->entries[slot_index]);
    return byte_buffer_append(history->entries[slot_index], text);
}

/**
 * replace prompt text with text and hide any active completion popup.
 *
 * @param workspace active editor workspace.
 * @param text replacement prompt bytes.
 * @return success on success, or an OOM error.
 */
static ExecStatus set_prompt_text(Workspace* workspace, ByteSlice text) {
    byte_buffer_clear(workspace->prompt.text);
    if (text.len > 0) {
        TRY(ensure_buf(&workspace->prompt.text, workspace->allocator));
        TRY(byte_buffer_append(workspace->prompt.text, text));
    }
    workspace->prompt.cursor = narrow_u32(byte_buffer_length(workspace->prompt.text));
    workspace->prompt.edit_gen += 1U;
    reset_completion(workspace);
    byte_buffer_clear(workspace->prompt.cands);
    workspace->prompt.cand_count = 0;
    workspace->prompt.popup_hidden = true;
    return STATUS_OK;
}

/**
 * step backward or forward through prompt history while preserving the draft line.
 *
 * @param workspace active editor workspace.
 * @param move_up true to step to an older entry, false for newer.
 * @return success on success, or an OOM error.
 */
static ExecStatus history_step(Workspace* workspace, bool move_up) {
    PromptHistKind category = PROMPT_HIST_COMMAND;
    if (!hist_category(workspace->prompt.kind, &category)) {
        return STATUS_OK;
    }
    const PromptHistory* history = &workspace->prompt_hist[category];
    if (move_up) {
        if (history->count == 0U) {
            return STATUS_OK;
        }
        if (workspace->prompt.hist_cursor < 0) {
            byte_buffer_clear(workspace->prompt.draft);
            if (byte_buffer_length(workspace->prompt.text) > 0) {
                TRY(ensure_buf(&workspace->prompt.draft, workspace->allocator));
                TRY(byte_buffer_append(
                    workspace->prompt.draft, byte_buffer_slice(workspace->prompt.text)
                ));
            }
            workspace->prompt.hist_cursor = narrow_i32(static_cast(u64, history->count) - 1U);
        } else if (workspace->prompt.hist_cursor > 0) {
            workspace->prompt.hist_cursor -= 1;
        } else {
            return STATUS_OK;
        }
        u32 offset = static_cast(u32, workspace->prompt.hist_cursor);
        u32 phys = (history->head + offset) % PROMPT_HIST_CAP;
        return set_prompt_text(workspace, byte_buffer_slice(history->entries[phys]));
    }
    if (workspace->prompt.hist_cursor < 0) {
        return STATUS_OK;
    }
    if (static_cast(u32, workspace->prompt.hist_cursor) + 1U < history->count) {
        workspace->prompt.hist_cursor += 1;
        u32 offset = static_cast(u32, workspace->prompt.hist_cursor);
        u32 phys = (history->head + offset) % PROMPT_HIST_CAP;
        return set_prompt_text(workspace, byte_buffer_slice(history->entries[phys]));
    }
    workspace->prompt.hist_cursor = -1;
    return set_prompt_text(workspace, byte_buffer_slice(workspace->prompt.draft));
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
        TRY(history_push(workspace, PROMPT_COMMAND, command));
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
        *out_status = prompt_complete(workspace, frame, (chord.mods & KEY_MOD_SHIFT) != 0U);
        return true;
    }
    bool shown = ex_popup_visible(workspace);
    bool ctrl_n = is_ctrl_key(chord, 'n');
    bool ctrl_p = is_ctrl_key(chord, 'p');
    bool nav_key = ctrl_n || ctrl_p;
    if (popup_enabled(workspace) && nav_key) {
        *out_status = prompt_highlight(workspace, ctrl_p);
        return true;
    }
    bool can_accept = shown && chord.code == KEY_ENTER;
    bool highlight_only = workspace->prompt.completing && !workspace->prompt.filled;
    if (can_accept && highlight_only) {
        *out_status = accept_highlight(workspace, frame);
        return true;
    }
    if (shown && chord.code == KEY_ESC) {
        reset_completion(workspace);
        workspace->prompt.popup_hidden = true;
        *out_status = STATUS_OK;
        return true;
    }
    reset_completion(workspace);
    if (chord.code == KEY_ESC || is_ctrl_key(chord, 'c')) {
        *out_status = ex_prompt_cancel(workspace);
        return true;
    }
    bool up_or_down = chord.code == KEY_UP || chord.code == KEY_DOWN;
    if (up_or_down && chord.mods == 0) {
        *out_hist_nav = true;
        *out_status = history_step(workspace, chord.code == KEY_UP);
        return true;
    }
    if (chord.code == KEY_ENTER) {
        if (!is_cmd) {
            ExecStatus status = STATUS_OK;
            if (byte_buffer_length(workspace->prompt.text) > 0) {
                ByteSlice entry = byte_buffer_slice(workspace->prompt.text);
                status = history_push(workspace, workspace->prompt.kind, entry);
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
        reset_completion(workspace);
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
    bool refresh = status == STATUS_OK && popup_enabled(workspace);
    bool should_refresh = refresh && !workspace->prompt.completing;
    if (should_refresh && !hist_nav) {
        bool unchanged = workspace->prompt.edit_gen == generation;
        workspace->prompt.popup_hidden = workspace->prompt.popup_hidden && unchanged;
        status = cache_refresh(workspace, frame);
    }
    bool searching = workspace->mode == MODE_COMMAND && workspace->prompt.kind != PROMPT_COMMAND;
    bool edited = searching && workspace->prompt.edit_gen != generation;
    if (status == STATUS_OK && edited) {
        return pattern_changed(workspace);
    }
    return status;
}
