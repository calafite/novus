/*
 * author: Walter Linhares
 * created: 2026-11-26
 * modified: 2026-12-28
 */
#include "lsp/mirror.h"

#include "buffer/buffer.h"
#include "buffer/text_source.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/pages.h"
#include "core/slice.h"
#include "core/types.h"
#include "jsonw.h"
#include "lsp/encoding.h"
#include "lsp_test_internal.h"
#include "mirror_internal.h"

#include <assert.h>
#include <stdint.h>

static constexpr u64 POS_LIMIT = INT32_MAX;

/**
 * lazily allocate a ByteBuffer owned by allocator when slot is null.
 */
static ExecStatus ensure_buf(Allocator allocator, ByteBuffer** slot) {
    if (*slot != nullptr) {
        return STATUS_OK;
    }
    return byte_buffer_create(allocator, 0, slot);
}

/**
 * initialize an embedded or stack-local document mirror using allocator.
 */
void lsp_mirror_init(LspMirror* mirror, Allocator allocator) {
    assert(mirror != nullptr);
    assert(allocator_is_valid(allocator));
    *mirror = (LspMirror){ .allocator = allocator };
}

/**
 * release all heap buffers owned by mirror without freeing mirror itself.
 */
void lsp_mirror_deinit(LspMirror* mirror) {
    assert(mirror != nullptr);
    Allocator allocator = mirror->allocator;
    byte_buffer_destroy(mirror->text);
    byte_buffer_destroy(mirror->lines);
    byte_buffer_destroy(mirror->text_next);
    byte_buffer_destroy(mirror->lines_next);
    byte_buffer_destroy(mirror->newlines);
    *mirror = (LspMirror){ .allocator = allocator };
}

/**
 * allocate an opaque empty document mirror backed by allocator.
 */
[[nodiscard]] ExecStatus lsp_mirror_create(Allocator allocator, LspMirror** out_mirror) {
    if (out_mirror == nullptr || !allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    *out_mirror = nullptr;
    void* raw = nullptr;
    TRY(allocator_alloc(allocator, sizeof(LspMirror), alignof(LspMirror), &raw));
    LspMirror* mirror = reinterpret_cast(LspMirror*, raw);
    lsp_mirror_init(mirror, allocator);
    *out_mirror = mirror;
    return STATUS_OK;
}

/**
 * release all heap buffers owned by mirror and free mirror itself; ignores null.
 */
void lsp_mirror_destroy(LspMirror* mirror) {
    if (mirror == nullptr) {
        return;
    }
    Allocator allocator = mirror->allocator;
    lsp_mirror_deinit(mirror);
    allocator_free(allocator, mirror, sizeof(LspMirror));
}

/**
 * empty mirrored text and its line start offset index.
 */
void lsp_mirror_clear(LspMirror* mirror) {
    assert(mirror != nullptr);
    byte_buffer_clear(mirror->text);
    byte_buffer_clear(mirror->lines);
}

/**
 * return a const pointer to the array of line start offsets after line zero.
 */
static const u64* line_starts(const LspMirror* mirror) {
    return reinterpret_cast(
        const u64*, reinterpret_cast(const void*, byte_buffer_data(mirror->lines))
    );
}

/**
 * return the number of line breaks indexed in mirror.
 */
static u64 starts_count(const LspMirror* mirror) {
    return byte_buffer_length(mirror->lines) / static_cast(u64, sizeof(u64));
}

/**
 * return a read-only view of the full mirrored document text for whitebox tests.
 */
[[nodiscard]] ByteSlice lsp_mirror_text(const LspMirror* mirror) {
    assert(mirror != nullptr);
    return byte_buffer_slice(mirror->text);
}

/**
 * return the total number of lines represented by mirror.
 */
u64 lsp_mirror_line_count(const LspMirror* mirror) {
    return starts_count(mirror) + 1U;
}

/**
 * scan mirrored text and rebuild the table of byte offsets following each LF.
 */
static ExecStatus index_lines(LspMirror* mirror) {
    byte_buffer_clear(mirror->lines);
    u64 at = 0;
    u64 found = 0;
    ByteSlice all = byte_buffer_slice(mirror->text);
    while (slice_find_byte(slice_drop(all, at), '\n', &found)) {
        u64 start = at + found + 1U;
        TRY(ensure_buf(mirror->allocator, &mirror->lines));
        ExecStatus status = byte_buffer_append(
            mirror->lines, slice_from_parts(reinterpret_cast(const u8*, &start), sizeof(start))
        );
        if (status != STATUS_OK) {
            return status;
        }
        at = start;
    }
    return STATUS_OK;
}

/**
 * replace mirrored content from a slice and rebuild line offsets.
 */
[[nodiscard]] ExecStatus lsp_mirror_set_text(LspMirror* mirror, ByteSlice text) {
    assert(mirror != nullptr);
    if (text.len > LSP_DOC_MAX_BYTES) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(ensure_buf(mirror->allocator, &mirror->text));
    byte_buffer_clear(mirror->text);
    ExecStatus status = byte_buffer_append(mirror->text, text);
    if (status == STATUS_OK) {
        status = index_lines(mirror);
    }
    return status;
}

/**
 * copy all bytes from buffer through its TextSource interface and rebuild line offsets.
 */
[[nodiscard]] ExecStatus lsp_mirror_load_buffer(LspMirror* mirror, const Buffer* buffer) {
    assert(mirror != nullptr);
    assert(buffer != nullptr);
    TextSource source = buffer_text_source(buffer);
    u64 total = text_source_total_bytes(source);
    if (total > LSP_DOC_MAX_BYTES) {
        return STATUS_ERR_OVERFLOW;
    }
    TRY(ensure_buf(mirror->allocator, &mirror->text));
    byte_buffer_clear(mirror->text);
    ExecStatus status = byte_buffer_reserve(mirror->text, total);
    u64 offset = 0;
    while (status == STATUS_OK && offset < total) {
        ByteOffset chunk_start = { .raw = 0 };
        ByteSlice chunk = text_source_chunk_at(source, (ByteOffset){ .raw = offset }, &chunk_start);
        if (chunk.len == 0) {
            break;
        }
        assert(chunk_start.raw <= offset);
        u64 skip = offset - chunk_start.raw;
        assert(skip < chunk.len);
        ByteSlice part = slice_drop(chunk, skip);
        status = byte_buffer_append(mirror->text, part);
        offset += part.len;
    }
    if (status == STATUS_OK) {
        status = index_lines(mirror);
    }
    return status;
}

/**
 * binary-search the zero-based line index containing byte.
 */
static u64 line_of(const LspMirror* mirror, u64 byte) {
    const u64* starts = line_starts(mirror);
    u64 low = 0;
    u64 high = starts_count(mirror);
    while (low < high) {
        u64 middle = low + ((high - low) / 2U);
        if (starts[middle] <= byte) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return low;
}

/**
 * return the starting byte offset of line.
 */
static u64 line_begin(const LspMirror* mirror, u64 line) {
    if (line == 0) {
        return 0;
    }
    return line_starts(mirror)[line - 1U];
}

/**
 * return the byte offset of the line break LF, or text length for the final line.
 */
static u64 line_end_raw(const LspMirror* mirror, u64 line) {
    if (line < starts_count(mirror)) {
        return line_starts(mirror)[line] - 1U;
    }
    return byte_buffer_length(mirror->text);
}

/**
 * return the exclusive content end offset of line, stripping a CR preceding LF.
 */
static u64 line_end(const LspMirror* mirror, u64 line) {
    u64 end = line_end_raw(mirror, line);
    if (line >= starts_count(mirror)) {
        return end;
    }
    if (end > line_begin(mirror, line) && byte_buffer_data(mirror->text)[end - 1U] == '\r') {
        return end - 1U;
    }
    return end;
}

/**
 * borrow the bytes of line without its trailing LF or preceding CR.
 */
ByteSlice lsp_mirror_line(const LspMirror* mirror, u64 line) {
    assert(line < lsp_mirror_line_count(mirror));
    u64 begin = line_begin(mirror, line);
    return slice_from_parts(byte_buffer_data(mirror->text) + begin, line_end(mirror, line) - begin);
}

/**
 * convert a byte offset into an LSP line and character pair.
 */
bool lsp_mirror_pos_from_byte(
    const LspMirror* mirror,
    LspEncoding encoding,
    u64 byte,
    LspPos* out
) {
    u64 text_len = byte_buffer_length(mirror->text);
    u64 at = min_u64(byte, text_len);
    u64 line = line_of(mirror, at);
    u64 begin = line_begin(mirror, line);
    u64 end = line_end(mirror, line);
    if (at > end) {
        return false;
    }
    ByteSlice slice = slice_from_parts(byte_buffer_data(mirror->text) + begin, end - begin);
    u64 column = lsp_col_from_byte(slice, at - begin, encoding);
    if (line > POS_LIMIT || column > POS_LIMIT) {
        return false;
    }
    *out = (LspPos){ .line = narrow_u32(line), .character = narrow_u32(column) };
    return true;
}

/**
 * convert an LSP position into a byte offset clamped to document and line bounds.
 */
u64 lsp_mirror_byte_from_pos(const LspMirror* mirror, LspEncoding encoding, LspPos target) {
    u64 lines = lsp_mirror_line_count(mirror);
    if (target.line >= lines) {
        return byte_buffer_length(mirror->text);
    }
    u64 begin = line_begin(mirror, target.line);
    ByteSlice line = lsp_mirror_line(mirror, target.line);
    return begin + lsp_byte_from_col(line, target.character, encoding);
}

/**
 * append a JSON position object for target to out.
 */
static ExecStatus emit_pos(PageList* out, LspPos target) {
    ExecStatus status = jsonw_raw(out, SLICE_LIT("{\"line\":"));
    if (status == STATUS_OK) {
        status = jsonw_u64(out, target.line);
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(out, SLICE_LIT(",\"character\":"));
    }
    if (status == STATUS_OK) {
        status = jsonw_u64(out, target.character);
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(out, SLICE_LIT("}"));
    }
    return status;
}

/**
 * append one ranged content change JSON object, prefixing a comma when out is non-empty.
 */
static ExecStatus emit_change(PageList* out, LspPos start, LspPos end, ByteSlice text) {
    ExecStatus status = STATUS_OK;
    if (page_list_length(out) > 0) {
        status = jsonw_raw(out, SLICE_LIT(","));
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(out, SLICE_LIT("{\"range\":{\"start\":"));
    }
    if (status == STATUS_OK) {
        status = emit_pos(out, start);
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(out, SLICE_LIT(",\"end\":"));
    }
    if (status == STATUS_OK) {
        status = emit_pos(out, end);
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(out, SLICE_LIT("},\"text\":"));
    }
    if (status == STATUS_OK) {
        status = jsonw_string(out, text);
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(out, SLICE_LIT("}"));
    }
    return status;
}

/**
 * validate that all edits are sorted, disjoint, and within the mirrored text bounds.
 */
static bool edits_fit(const LspMirror* mirror, const LspEdit* edits, u64 count) {
    u64 end = 0;
    u64 text_len = byte_buffer_length(mirror->text);
    for (u64 index = 0; index < count; index += 1U) {
        const LspEdit* edit = &edits[index];
        if (edit->pos < end || edit->del_len > text_len) {
            return false;
        }
        if (edit->pos > text_len - edit->del_len) {
            return false;
        }
        end = edit->pos + edit->del_len;
    }
    return true;
}

/**
 * emit incremental JSON content changes in reverse order so earlier ranges stay valid.
 */
static ExecStatus emit_edits(
    const LspMirror* mirror,
    const LspMirrorApply* apply,
    PageList* out,
    bool* out_need_full
) {
    u64 inserted_end = apply->inserted.len;
    for (u64 index = apply->count; index > 0; index -= 1U) {
        const LspEdit* edit = &apply->edits[index - 1U];
        inserted_end -= edit->ins_len;
        LspPos start = { 0 };
        LspPos end = { 0 };
        bool start_ok = lsp_mirror_pos_from_byte(mirror, apply->encoding, edit->pos, &start);
        bool end_ok =
            lsp_mirror_pos_from_byte(mirror, apply->encoding, edit->pos + edit->del_len, &end);
        if (!start_ok || !end_ok) {
            *out_need_full = true;
            return STATUS_OK;
        }
        ByteSlice slice = slice_sub(apply->inserted, inserted_end, inserted_end + edit->ins_len);
        ExecStatus status = emit_change(out, start, end, slice);
        if (status != STATUS_OK) {
            return status;
        }
    }
    return STATUS_OK;
}

/**
 * record new line start offsets introduced by one edit's inserted text.
 */
static ExecStatus scan_inserted_lines(LspMirror* mirror, const LspEdit* edit, ByteSlice text) {
    u64 at = 0;
    u64 found = 0;
    while (slice_find_byte(slice_drop(text, at), '\n', &found)) {
        u64 start = edit->new_pos + at + found + 1U;
        TRY(ensure_buf(mirror->allocator, &mirror->newlines));
        ExecStatus status = byte_buffer_append(
            mirror->newlines, slice_from_parts(reinterpret_cast(const u8*, &start), sizeof(start))
        );
        if (status != STATUS_OK) {
            return status;
        }
        at += found + 1U;
    }
    return STATUS_OK;
}

/**
 * build the post-edit text buffer and collect newly inserted line breaks.
 */
static ExecStatus rebuild(LspMirror* mirror, const LspMirrorApply* apply) {
    u64 grown = 0;
    u64 shrunk = 0;
    for (u64 index = 0; index < apply->count; index += 1U) {
        grown += apply->edits[index].ins_len;
        shrunk += apply->edits[index].del_len;
    }
    TRY(ensure_buf(mirror->allocator, &mirror->text_next));
    byte_buffer_clear(mirror->text_next);
    byte_buffer_clear(mirror->newlines);
    ByteSlice text_slice = byte_buffer_slice(mirror->text);
    ExecStatus status = byte_buffer_reserve(mirror->text_next, text_slice.len + grown - shrunk);
    u64 previous = 0;
    u64 inserted_off = 0;
    for (u64 index = 0; status == STATUS_OK && index < apply->count; index += 1U) {
        const LspEdit* edit = &apply->edits[index];
        status = byte_buffer_append(mirror->text_next, slice_sub(text_slice, previous, edit->pos));
        ByteSlice piece = slice_sub(apply->inserted, inserted_off, inserted_off + edit->ins_len);
        if (status == STATUS_OK) {
            status = byte_buffer_append(mirror->text_next, piece);
        }
        if (status == STATUS_OK) {
            status = scan_inserted_lines(mirror, edit, piece);
        }
        previous = edit->pos + edit->del_len;
        inserted_off += edit->ins_len;
    }
    if (status == STATUS_OK) {
        status = byte_buffer_append(mirror->text_next, slice_drop(text_slice, previous));
    }
    return status;
}

/**
 * merge surviving old line starts with newly inserted line starts into lines_next.
 */
static ExecStatus merge_lines(LspMirror* mirror, const LspEdit* edits, u64 count) {
    u64 old_count = starts_count(mirror);
    u64 new_count = byte_buffer_length(mirror->newlines) / static_cast(u64, sizeof(u64));
    u64 bytes = (old_count + new_count) * static_cast(u64, sizeof(u64));
    TRY(ensure_buf(mirror->allocator, &mirror->lines_next));
    ExecStatus status = byte_buffer_resize(mirror->lines_next, bytes);
    if (status != STATUS_OK) {
        return status;
    }
    const u64* old_starts = line_starts(mirror);
    const u64* fresh = reinterpret_cast(
        const u64*, reinterpret_cast(const void*, byte_buffer_data(mirror->newlines))
    );
    u64* target = reinterpret_cast(
        u64*, reinterpret_cast(void*, byte_buffer_mutable_data(mirror->lines_next))
    );
    u64 old_index = 0;
    u64 out_index = 0;
    u64 fresh_index = 0;
    u64 grown = 0;
    u64 shrunk = 0;
    for (u64 index = 0; index < count; index += 1U) {
        const LspEdit* edit = &edits[index];
        while (old_index < old_count && old_starts[old_index] <= edit->pos) {
            target[out_index] = old_starts[old_index] + grown - shrunk;
            out_index += 1U;
            old_index += 1U;
        }
        while (old_index < old_count && old_starts[old_index] <= edit->pos + edit->del_len) {
            old_index += 1U;
        }
        while (fresh_index < new_count && fresh[fresh_index] <= edit->new_pos + edit->ins_len) {
            target[out_index] = fresh[fresh_index];
            out_index += 1U;
            fresh_index += 1U;
        }
        grown += edit->ins_len;
        shrunk += edit->del_len;
    }
    while (old_index < old_count) {
        target[out_index] = old_starts[old_index] + grown - shrunk;
        out_index += 1U;
        old_index += 1U;
    }
    return byte_buffer_resize(mirror->lines_next, out_index * static_cast(u64, sizeof(u64)));
}

/**
 * exchange two ByteBuffer pointers without copying their allocations.
 */
static void swap_bufs(ByteBuffer** left, ByteBuffer** right) {
    ByteBuffer* saved = *left;
    *left = *right;
    *right = saved;
}

/**
 * validate, optionally serialize, and atomically commit an edit batch to mirror.
 */
[[nodiscard]] ExecStatus lsp_mirror_apply(
    LspMirror* mirror,
    const LspMirrorApply* apply,
    PageList* out,
    bool* out_need_full
) {
    assert(mirror != nullptr);
    assert(apply != nullptr);
    assert(out_need_full != nullptr);
    if (!edits_fit(mirror, apply->edits, apply->count)) {
        return STATUS_ERR_CONFLICT;
    }
    u64 inserted_total = 0;
    for (u64 index = 0; index < apply->count; index += 1U) {
        inserted_total += apply->edits[index].ins_len;
    }
    if (inserted_total != apply->inserted.len) {
        return STATUS_ERR_CONFLICT;
    }
    ExecStatus status = STATUS_OK;
    if (apply->incremental && !*out_need_full) {
        status = emit_edits(mirror, apply, out, out_need_full);
    }
    if (status == STATUS_OK) {
        status = rebuild(mirror, apply);
    }
    if (status == STATUS_OK) {
        status = merge_lines(mirror, apply->edits, apply->count);
    }
    if (status != STATUS_OK) {
        return status;
    }
    swap_bufs(&mirror->text, &mirror->text_next);
    swap_bufs(&mirror->lines, &mirror->lines_next);
    return STATUS_OK;
}

/**
 * write the full mirrored document text as a JSON content change object.
 */
[[nodiscard]] ExecStatus lsp_mirror_emit_full(const LspMirror* mirror, PageList* out) {
    ExecStatus status = jsonw_raw(out, SLICE_LIT("{\"text\":"));
    if (status == STATUS_OK) {
        status = jsonw_string(out, byte_buffer_slice(mirror->text));
    }
    if (status == STATUS_OK) {
        status = jsonw_raw(out, SLICE_LIT("}"));
    }
    return status;
}
