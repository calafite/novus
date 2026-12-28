/*
 * author: Walter Linhares
 * created: 2026-11-22
 * modified: 2026-12-27
 */
#include "grammar/parse.h"

#include "buffer/buffer.h"
#include "buffer/change.h"
#include "buffer/observer.h"
#include "buffer/text_source.h"
#include "buffer/undo.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "grammar/grammar.h"
#include "grammar_internal.h"
#include "syntax/highlight_provider.h"

#include <assert.h>
#include <tree_sitter/api.h>

typedef struct {
    u64 old_pos;
    u64 old_len;
    u64 new_pos;
    u64 new_len;
    u64 nl_first;
    u64 nl_count;
    u64 tail;
} EditRec;

typedef struct {
    const Change* items;
    const u64* new_starts;
    u64 count;
    bool inverse;
} StepView;

/**
 * append one raw value to a byte buffer.
 *
 * @param buffer target byte buffer handle
 * @param data pointer to value bytes
 * @param length byte size to append
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus bb_append_raw(ByteBuffer* buffer, const void* data, u64 length) {
    return byte_buffer_append(buffer, slice_from_parts(reinterpret_cast(const u8*, data), length));
}

/**
 * discard the current syntax tree and line-start mirror while retaining the parser.
 *
 * @param parse non-null parse handle
 */
static void drop_tree(GrammarParse* parse) {
    if (parse->tree != nullptr) {
        ts_tree_delete(parse->tree);
        parse->tree = nullptr;
    }
    if (parse->parser != nullptr) {
        ts_parser_reset(parse->parser);
    }
    parse->mirror_valid = false;
    parse->in_progress = false;
    byte_buffer_clear(parse->lines);
    parse->text_len = 0;
}

/**
 * release the syntax tree, query cursor, and parser instances.
 *
 * @param parse non-null parse handle
 */
static void release_parser(GrammarParse* parse) {
    drop_tree(parse);
    if (parse->cursor != nullptr) {
        ts_query_cursor_delete(parse->cursor);
        parse->cursor = nullptr;
    }
    if (parse->parser != nullptr) {
        ts_parser_delete(parse->parser);
        parse->parser = nullptr;
    }
}

/**
 * allocate an opaque per-buffer Tree-sitter parse state backed by allocator.
 *
 * @param allocator valid allocator owning the parse state and internal scratch buffers
 * @param out_parse non-null output receiving the created parse handle
 * @return execution status; STATUS_OK on success, or an invalid argument or allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_create(Allocator allocator, GrammarParse** out_parse) {
    if (out_parse == nullptr) {
        return STATUS_ERR_INVALID;
    }
    *out_parse = nullptr;
    if (!allocator_is_valid(allocator)) {
        return STATUS_ERR_INVALID;
    }
    GrammarParse* parse = nullptr;
    TRY(allocator_new(allocator, GrammarParse, &parse));
    parse->allocator = allocator;
    ExecStatus status = STATUS_OK;
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &parse->lines));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &parse->lines_next));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &parse->edits));
    TRY_CLEANUP(byte_buffer_create(allocator, 0, &parse->newlines));
    TRY_CLEANUP(ghl_scratch_create(allocator, &parse->hl));
    *out_parse = parse;
    return STATUS_OK;

cleanup:
    grammar_parse_destroy(parse);
    return status;
}

/**
 * release a parse state, its parser, tree, query cursor, and scratch buffers.
 *
 * @param parse parse handle to destroy, or null for a no-op
 */
void grammar_parse_destroy(GrammarParse* parse) {
    if (parse == nullptr) {
        return;
    }
    Allocator allocator = parse->allocator;
    release_parser(parse);
    byte_buffer_destroy(parse->lines);
    byte_buffer_destroy(parse->lines_next);
    byte_buffer_destroy(parse->edits);
    byte_buffer_destroy(parse->newlines);
    ghl_scratch_destroy(parse->hl);
    allocator_delete(allocator, GrammarParse, parse);
}

/**
 * attach a loaded language from registry to parse, or detach when id is GRAMMAR_NULL.
 *
 * @param parse non-null parse handle
 * @param registry grammar registry owning id, nullable when detaching with GRAMMAR_NULL
 * @param id loaded grammar identifier to attach, or GRAMMAR_NULL to detach
 * @return execution status; STATUS_OK on success, STATUS_ERR_INVALID if unsupported by parser, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] ExecStatus grammar_parse_attach(
    GrammarParse* parse,
    const GrammarRegistry* registry,
    GrammarId id
) {
    assert(parse != nullptr);
    drop_tree(parse);
    parse->needs_parse = false;
    parse->want = 0;
    if (grammar_id_is_null(id)) {
        release_parser(parse);
        parse->lang = GRAMMAR_NULL;
        parse->bound_registry = nullptr;
        return STATUS_OK;
    }
    assert(registry != nullptr);
    const GrammarLang* lang = grammar_lang(registry, id);
    assert(lang->loaded);
    if (parse->parser == nullptr) {
        parse->parser = ts_parser_new();
        if (parse->parser == nullptr) {
            parse->lang = GRAMMAR_NULL;
            parse->bound_registry = nullptr;
            return STATUS_ERR_OOM;
        }
    }
    if (!ts_parser_set_language(parse->parser, lang->language)) {
        release_parser(parse);
        parse->lang = GRAMMAR_NULL;
        parse->bound_registry = nullptr;
        return STATUS_ERR_INVALID;
    }
    parse->lang = id;
    parse->bound_registry = registry;
    parse->needs_parse = true;
    return STATUS_OK;
}

/**
 * bind non-owning registry and buffer references used by HighlightProvider and BufferObserver.
 *
 * @param parse non-null parse handle
 * @param registry non-owning grammar registry pointer, or null to unbind
 * @param buffer non-owning buffer pointer, or null to unbind
 */
void grammar_parse_bind(
    GrammarParse* parse,
    const GrammarRegistry* registry,
    const Buffer* buffer
) {
    assert(parse != nullptr);
    parse->bound_registry = registry;
    parse->bound_buffer = buffer;
}

/**
 * drop the current syntax tree so the next advance performs a full parse.
 *
 * @param parse non-null parse handle
 */
void grammar_parse_reset(GrammarParse* parse) {
    assert(parse != nullptr);
    drop_tree(parse);
    parse->needs_parse = !grammar_id_is_null(parse->lang);
    parse->want = 0;
}

/**
 * return the currently attached grammar identifier, or GRAMMAR_NULL when inactive.
 *
 * @param parse non-null parse handle
 * @return attached grammar identifier
 */
[[nodiscard]] GrammarId grammar_parse_lang(const GrammarParse* parse) {
    assert(parse != nullptr);
    return parse->lang;
}

/**
 * report whether a language is currently attached to parse.
 *
 * @param parse non-null parse handle
 * @return true when parse has a non-null attached grammar
 */
[[nodiscard]] bool grammar_parse_is_active(const GrammarParse* parse) {
    assert(parse != nullptr);
    return !grammar_id_is_null(parse->lang);
}

/**
 * report whether parse requires an advance step to refresh its syntax tree.
 *
 * @param parse non-null parse handle
 * @return true when active and the syntax tree is missing or stale
 */
[[nodiscard]] bool grammar_parse_has_work(const GrammarParse* parse) {
    assert(parse != nullptr);
    return grammar_parse_is_active(parse) && parse->needs_parse;
}

/**
 * report whether parse currently holds a built syntax tree.
 *
 * @param parse non-null parse handle
 * @return true when a syntax tree exists
 */
[[nodiscard]] bool grammar_parse_has_tree(const GrammarParse* parse) {
    assert(parse != nullptr);
    return parse->tree != nullptr;
}

/**
 * report whether parse currently holds a halted incremental parse awaiting resumption.
 *
 * @param parse non-null parse handle
 * @return true when an advance halted before completion
 */
[[nodiscard]] bool grammar_parse_in_progress(const GrammarParse* parse) {
    assert(parse != nullptr);
    return parse->in_progress;
}

/**
 * return a read-only pointer to the line-start mirror array.
 *
 * @param parse non-null parse handle
 * @return const pointer to mirrored line start offsets
 */
[[nodiscard]] static const u64* line_starts(const GrammarParse* parse) {
    return reinterpret_cast(const u64*, byte_buffer_data(parse->lines));
}

/**
 * return the number of stored line start offsets after line zero.
 *
 * @param parse non-null parse handle
 * @return count of mirrored line starts
 */
[[nodiscard]] static u64 line_start_count(const GrammarParse* parse) {
    return byte_buffer_length(parse->lines) / static_cast(u64, sizeof(u64));
}

/**
 * convert a byte offset into Tree-sitter row and column coordinates using the line mirror.
 *
 * @param parse non-null parse handle holding a valid mirror
 * @param offset byte offset in mirrored coordinates
 * @return row and column point corresponding to offset
 */
[[nodiscard]] static TSPoint point_of(const GrammarParse* parse, u64 offset) {
    const u64* starts = line_starts(parse);
    u64 lo = 0;
    u64 hi = line_start_count(parse);
    while (lo < hi) {
        u64 mid = lo + (hi - lo) / 2U;
        if (starts[mid] <= offset) {
            lo = mid + 1U;
        } else {
            hi = mid;
        }
    }
    u64 line_start = 0;
    if (lo > 0) {
        line_start = starts[lo - 1U];
    }
    return (TSPoint){ .row = narrow_u32(lo), .column = narrow_u32(offset - line_start) };
}

/**
 * scan the entire text source to rebuild the mirrored line-start offset table.
 *
 * @param parse non-null parse handle
 * @param source valid text source representing the parsed text
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus build_mirror(GrammarParse* parse, TextSource source) {
    byte_buffer_clear(parse->lines);
    u64 total = text_source_total_bytes(source);
    u64 offset = 0;
    while (offset < total) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk = text_source_chunk_at(source, byte_offset(offset), &chunk_start);
        if (chunk.len == 0) {
            break;
        }
        u64 skip = offset - chunk_start.raw;
        ByteSlice part = slice_drop(chunk, skip);
        u64 at = 0;
        u64 idx = 0;
        while (slice_find_byte(slice_drop(part, at), '\n', &idx)) {
            u64 start = offset + at + idx + 1U;
            TRY(bb_append_raw(parse->lines, &start, sizeof(start)));
            at += idx + 1U;
        }
        offset += part.len;
    }
    parse->text_len = offset;
    parse->mirror_valid = true;
    return STATUS_OK;
}

/**
 * record newline start offsets within the inserted span of an edit record.
 *
 * @param parse non-null parse handle owning the newlines scratch buffer
 * @param source valid text source reflecting the post-edit text
 * @param rec edit record receiving nl_first, nl_count, and tail length
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus scan_inserted(
    GrammarParse* parse,
    TextSource source,
    EditRec* rec
) {
    rec->nl_first = byte_buffer_length(parse->newlines) / static_cast(u64, sizeof(u64));
    rec->nl_count = 0;
    rec->tail = rec->new_len;
    u64 done = 0;
    while (done < rec->new_len) {
        ByteOffset chunk_start = byte_offset(0);
        ByteSlice chunk =
            text_source_chunk_at(source, byte_offset(rec->new_pos + done), &chunk_start);
        if (chunk.len == 0) {
            break;
        }
        u64 skip = (rec->new_pos + done) - chunk_start.raw;
        u64 take = min_u64(chunk.len - skip, rec->new_len - done);
        ByteSlice part = slice_sub(chunk, skip, skip + take);
        u64 at = 0;
        u64 idx = 0;
        while (slice_find_byte(slice_drop(part, at), '\n', &idx)) {
            u64 start = rec->new_pos + done + at + idx + 1U;
            TRY(bb_append_raw(parse->newlines, &start, sizeof(start)));
            rec->nl_count += 1U;
            at += idx + 1U;
            rec->tail = rec->new_len - (done + at);
        }
        done += take;
    }
    assert(done == rec->new_len);
    return STATUS_OK;
}

/**
 * convert one ChangeSet entry into an EditRec oriented according to view->inverse.
 *
 * @param view step view describing the change direction
 * @param index zero-based change entry index
 * @return oriented edit record
 */
[[nodiscard]] static EditRec step_edit(const StepView* view, u64 index) {
    const Change* change = &view->items[index];
    u64 moved = view->new_starts[index];
    if (view->inverse) {
        return (EditRec){
            .old_pos = moved,
            .old_len = change->inserted_len,
            .new_pos = change->pos,
            .new_len = change->deleted_len,
        };
    }
    return (EditRec){
        .old_pos = change->pos,
        .old_len = change->deleted_len,
        .new_pos = moved,
        .new_len = change->inserted_len,
    };
}

/**
 * collect validated EditRec items and inserted newline offsets for one step.
 *
 * @param parse non-null parse handle
 * @param source valid text source reflecting the post-step text
 * @param view change step view
 * @return execution status; STATUS_OK on success, STATUS_ERR_CONFLICT on bounds mismatch, or
 * STATUS_ERR_OOM
 */
[[nodiscard]] static ExecStatus gather_edits(
    GrammarParse* parse,
    TextSource source,
    const StepView* view
) {
    byte_buffer_clear(parse->edits);
    byte_buffer_clear(parse->newlines);
    u64 end = 0;
    for (u64 index = 0; index < view->count; index += 1U) {
        EditRec rec = step_edit(view, index);
        if (rec.old_pos < end || rec.old_pos + rec.old_len > parse->text_len) {
            return STATUS_ERR_CONFLICT;
        }
        end = rec.old_pos + rec.old_len;
        TRY(scan_inserted(parse, source, &rec));
        TRY(bb_append_raw(parse->edits, &rec, sizeof(rec)));
    }
    return STATUS_OK;
}

/**
 * apply gathered edits to the Tree-sitter syntax tree in reverse offset order.
 *
 * @param parse non-null parse handle holding a live tree and valid mirror
 */
static void edit_tree(GrammarParse* parse) {
    const EditRec* recs = reinterpret_cast(const EditRec*, byte_buffer_data(parse->edits));
    u64 count = byte_buffer_length(parse->edits) / static_cast(u64, sizeof(EditRec));
    for (u64 index = count; index > 0; index -= 1U) {
        const EditRec* edit = &recs[index - 1U];
        TSPoint start = point_of(parse, edit->old_pos);
        TSPoint old_end = point_of(parse, edit->old_pos + edit->old_len);
        TSPoint new_end = { .row = start.row, .column = start.column + narrow_u32(edit->new_len) };
        if (edit->nl_count != 0) {
            new_end = (TSPoint){
                .row = start.row + narrow_u32(edit->nl_count),
                .column = narrow_u32(edit->tail),
            };
        }
        TSInputEdit ts_edit = {
            .start_byte = narrow_u32(edit->old_pos),
            .old_end_byte = narrow_u32(edit->old_pos + edit->old_len),
            .new_end_byte = narrow_u32(edit->old_pos + edit->new_len),
            .start_point = start,
            .old_end_point = old_end,
            .new_end_point = new_end,
        };
        ts_tree_edit(parse->tree, &ts_edit);
    }
}

/**
 * rebuild the line-start mirror after applying the gathered edits.
 *
 * @param parse non-null parse handle
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus merge_mirror(GrammarParse* parse) {
    const EditRec* recs = reinterpret_cast(const EditRec*, byte_buffer_data(parse->edits));
    u64 count = byte_buffer_length(parse->edits) / static_cast(u64, sizeof(EditRec));
    u64 old_count = line_start_count(parse);
    u64 new_nl = byte_buffer_length(parse->newlines) / static_cast(u64, sizeof(u64));
    TRY(
        byte_buffer_resize(parse->lines_next, (old_count + new_nl) * static_cast(u64, sizeof(u64)))
    );
    const u64* src = line_starts(parse);
    const u64* fresh = reinterpret_cast(const u64*, byte_buffer_data(parse->newlines));
    u64* dst = reinterpret_cast(u64*, byte_buffer_mutable_data(parse->lines_next));
    u64 src_idx = 0;
    u64 dst_idx = 0;
    u64 grown = 0;
    u64 shrunk = 0;
    for (u64 index = 0; index < count; index += 1U) {
        const EditRec* edit = &recs[index];
        while (src_idx < old_count && src[src_idx] <= edit->old_pos) {
            dst[dst_idx] = src[src_idx] + grown - shrunk;
            dst_idx += 1U;
            src_idx += 1U;
        }
        while (src_idx < old_count && src[src_idx] <= edit->old_pos + edit->old_len) {
            src_idx += 1U;
        }
        for (u64 nl = 0; nl < edit->nl_count; nl += 1U) {
            dst[dst_idx] = fresh[edit->nl_first + nl];
            dst_idx += 1U;
        }
        grown += edit->new_len;
        shrunk += edit->old_len;
    }
    while (src_idx < old_count) {
        dst[dst_idx] = src[src_idx] + grown - shrunk;
        dst_idx += 1U;
        src_idx += 1U;
    }
    TRY(byte_buffer_resize(parse->lines_next, dst_idx * static_cast(u64, sizeof(u64))));
    ByteBuffer* swap = parse->lines;
    parse->lines = parse->lines_next;
    parse->lines_next = swap;
    parse->text_len = parse->text_len + grown - shrunk;
    return STATUS_OK;
}

/**
 * gather edits, update the syntax tree, and advance the line-start mirror for one step.
 *
 * @param parse non-null parse handle
 * @param source valid text source reflecting the post-step text
 * @param view change step view
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus apply_step(
    GrammarParse* parse,
    TextSource source,
    const StepView* view
) {
    ExecStatus status = gather_edits(parse, source, view);
    if (status == STATUS_ERR_CONFLICT) {
        drop_tree(parse);
        return STATUS_OK;
    }
    if (status != STATUS_OK) {
        return status;
    }
    edit_tree(parse);
    return merge_mirror(parse);
}

/**
 * mark the tree stale and discard any halted incremental parse before editing.
 *
 * @param parse non-null parse handle
 */
static void begin_edit(GrammarParse* parse) {
    parse->needs_parse = true;
    if (parse->in_progress) {
        ts_parser_reset(parse->parser);
        parse->in_progress = false;
    }
}

/**
 * drop the syntax tree if the tracked length no longer matches buffer or exceeds the 32-bit cap.
 *
 * @param parse non-null parse handle
 * @param total total byte length of the post-edit buffer
 */
static void finish_edit(GrammarParse* parse, u64 total) {
    if (parse->tree == nullptr) {
        return;
    }
    const bool mismatched = parse->text_len != total || parse->text_len > GPARSE_MAX_BYTES;
    if (mismatched) {
        drop_tree(parse);
    }
}

/**
 * construct a StepView over a ChangeSet.
 *
 * @param changes non-null change set to view
 * @param inverse true when applying the change set in reverse
 * @return step view referencing changes
 */
[[nodiscard]] static StepView view_of(const ChangeSet* changes, bool inverse) {
    return (StepView){
        .items = change_set_items(changes),
        .new_starts = change_set_new_starts(changes),
        .count = change_set_count(changes),
        .inverse = inverse,
    };
}

/**
 * translate a committed change set reflected by buffer into incremental tree edits.
 *
 * @param parse non-null parse handle
 * @param buffer non-null buffer reflecting post-change contents
 * @param changes non-null change set applied to buffer
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_on_changes(
    GrammarParse* parse,
    const Buffer* buffer,
    const ChangeSet* changes
) {
    assert(parse != nullptr);
    assert(buffer != nullptr);
    assert(changes != nullptr);
    if (!grammar_parse_is_active(parse) || change_set_count(changes) == 0) {
        return STATUS_OK;
    }
    begin_edit(parse);
    if (parse->tree == nullptr) {
        return STATUS_OK;
    }
    TextSource source = buffer_text_source(buffer);
    StepView view = view_of(changes, false);
    ExecStatus status = apply_step(parse, source, &view);
    if (status != STATUS_OK) {
        drop_tree(parse);
        return status;
    }
    finish_edit(parse, text_source_total_bytes(source));
    return STATUS_OK;
}

/**
 * translate undo or redo steps reflected by buffer into incremental tree edits.
 *
 * @param parse non-null parse handle
 * @param buffer non-null buffer reflecting post-history contents
 * @param steps undo step array, nullable only when count is zero
 * @param count number of entries in steps
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_on_undo_steps(
    GrammarParse* parse,
    const Buffer* buffer,
    const UndoStep* steps,
    u64 count
) {
    assert(parse != nullptr);
    assert(buffer != nullptr);
    assert(steps != nullptr || count == 0);
    if (!grammar_parse_is_active(parse) || count == 0) {
        return STATUS_OK;
    }
    begin_edit(parse);
    if (parse->tree == nullptr) {
        return STATUS_OK;
    }
    if (count > 1U) {
        drop_tree(parse);
        return STATUS_OK;
    }
    const UndoNode* node = undo_tree_get_const(buffer_undo_tree(buffer), steps[0].node_id);
    TextSource source = buffer_text_source(buffer);
    StepView view = view_of(undo_node_changes(node), steps[0].is_inverse);
    ExecStatus status = apply_step(parse, source, &view);
    if (status != STATUS_OK) {
        drop_tree(parse);
        return status;
    }
    finish_edit(parse, text_source_total_bytes(source));
    return STATUS_OK;
}

/**
 * supply contiguous UTF-8 bytes from the active TextSource to Tree-sitter.
 *
 * @param payload parse handle pointer passed inside TSInput
 * @param byte requested byte offset within the document
 * @param position unused line and column hint from Tree-sitter
 * @param bytes_read output receiving the number of readable bytes returned
 * @return pointer to contiguous bytes at byte, or an empty string at or past EOF
 */
[[nodiscard]] static const char* read_input(
    void* payload,
    u32 byte,
    TSPoint position,
    u32* bytes_read
) {
    static_cast(void, position);
    GrammarParse* parse = static_cast(GrammarParse*, payload);
    *bytes_read = 0;
    if (static_cast(u64, byte) >= parse->input_total) {
        return "";
    }
    bool inside = parse->input_chunk.len > 0 && static_cast(u64, byte) >= parse->input_chunk_start
                  && static_cast(u64, byte) < parse->input_chunk_start + parse->input_chunk.len;
    if (!inside) {
        ByteOffset chunk_start = byte_offset(0);
        parse->input_chunk =
            text_source_chunk_at(parse->input_source, byte_offset(byte), &chunk_start);
        if (parse->input_chunk.len == 0) {
            return "";
        }
        parse->input_chunk_start = chunk_start.raw;
    }
    u64 offset = static_cast(u64, byte) - parse->input_chunk_start;
    *bytes_read = narrow_u32(min_u64(parse->input_chunk.len - offset, UINT32_MAX));
    return reinterpret_cast(const char*, parse->input_chunk.ptr + offset);
}

/**
 * check whether the monotonic parse deadline has expired.
 *
 * @param state tree-sitter parse state carrying GrammarParse payload
 * @return true when a nonzero deadline has been reached
 */
[[nodiscard]] static bool deadline_passed(TSParseState* state) {
    const GrammarParse* parse = static_cast(const GrammarParse*, state->payload);
    return parse->deadline_ns != 0 && fs_monotonic_ns() >= parse->deadline_ns;
}

/**
 * run one budgeted parsing step against buffer, halting once deadline_ns is reached.
 *
 * @param parse non-null parse handle
 * @param buffer non-null buffer supplying source bytes through TextSource
 * @param deadline_ns monotonic deadline in nanoseconds, or zero for unbounded work
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_advance(
    GrammarParse* parse,
    const Buffer* buffer,
    u64 deadline_ns
) {
    assert(parse != nullptr);
    assert(buffer != nullptr);
    if (!grammar_parse_has_work(parse)) {
        return STATUS_OK;
    }
    TextSource source = buffer_text_source(buffer);
    u64 total = text_source_total_bytes(source);
    if (total > GPARSE_MAX_BYTES) {
        drop_tree(parse);
        parse->needs_parse = false;
        return STATUS_OK;
    }
    parse->input_source = source;
    parse->input_total = total;
    parse->input_chunk = slice_empty();
    parse->input_chunk_start = 0;
    parse->deadline_ns = deadline_ns;
    TSInput input = {
        .payload = parse,
        .read = read_input,
        .encoding = TSInputEncodingUTF8,
        .decode = nullptr,
    };
    TSParseOptions options = { .payload = parse, .progress_callback = deadline_passed };
    TSTree* fresh = ts_parser_parse_with_options(parse->parser, parse->tree, input, options);
    parse->input_source = (TextSource){ 0 };
    if (fresh == nullptr) {
        parse->in_progress = true;
        return STATUS_OK;
    }
    if (parse->tree != nullptr) {
        ts_tree_delete(parse->tree);
    }
    parse->tree = fresh;
    parse->in_progress = false;
    parse->needs_parse = false;
    if (!parse->mirror_valid || parse->text_len != total) {
        return build_mirror(parse, source);
    }
    return STATUS_OK;
}

/**
 * collect flattened highlight spans over range from the current syntax tree.
 *
 * @param parse non-null parse handle
 * @param registry non-null grammar registry owning the attached language
 * @param buffer non-null buffer supplying source bytes through TextSource
 * @param range half-open byte range to highlight
 * @param out_spans non-null output receiving borrowed span slice and count
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] ExecStatus grammar_parse_collect(
    GrammarParse* parse,
    const GrammarRegistry* registry,
    const Buffer* buffer,
    ByteRange range,
    GrammarSpanList* out_spans
) {
    assert(parse != nullptr);
    assert(out_spans != nullptr);
    *out_spans = (GrammarSpanList){ 0 };
    if (!grammar_parse_is_active(parse) || parse->tree == nullptr) {
        return STATUS_OK;
    }
    assert(registry != nullptr);
    assert(buffer != nullptr);
    if (parse->cursor == nullptr) {
        parse->cursor = ts_query_cursor_new();
        if (parse->cursor == nullptr) {
            return STATUS_ERR_OOM;
        }
    }
    TextSource source = buffer_text_source(buffer);
    u64 total = text_source_total_bytes(source);
    ByteRange clamped = range_clamp(range, byte_offset(total));
    const GrammarLang* lang = grammar_lang(registry, parse->lang);
    GhlCollectSpec spec = {
        .scratch = parse->hl,
        .query = &lang->hl,
        .cursor = parse->cursor,
        .tree = parse->tree,
        .source = source,
        .range = clamped,
    };
    return ghl_collect(spec, out_spans);
}

/**
 * record a demand bound on the parse handle without lowering existing demand.
 *
 * @param context parse handle pointer stored inside HighlightProvider
 * @param bound exclusive byte offset upper bound
 */
static void provider_want(void* context, u64 bound) {
    GrammarParse* parse = static_cast(GrammarParse*, context);
    parse->want = max_u64(parse->want, bound);
}

/**
 * request that the entire document be parsed and highlighted.
 *
 * @param context parse handle pointer stored inside HighlightProvider
 */
static void provider_want_all(void* context) {
    GrammarParse* parse = static_cast(GrammarParse*, context);
    parse->want = SYNTAX_CLEAN;
}

/**
 * report whether incremental parsing work remains for the attached language.
 *
 * @param context const parse handle pointer stored inside HighlightProvider
 * @return true when parsing work remains
 */
[[nodiscard]] static bool provider_has_work(const void* context) {
    return grammar_parse_has_work(static_cast(const GrammarParse*, context));
}

/**
 * report whether the syntax tree matches the current document without pending parsing.
 *
 * @param context const parse handle pointer stored inside HighlightProvider
 * @return true when no parse is pending
 */
[[nodiscard]] static bool provider_is_clean(const void* context) {
    const GrammarParse* parse = static_cast(const GrammarParse*, context);
    return !parse->needs_parse;
}

/**
 * forward provider advance calls to grammar_parse_advance using budget.deadline_ns.
 *
 * @param context parse handle pointer stored inside HighlightProvider
 * @param buffer non-null buffer supplying source bytes
 * @param budget line and monotonic deadline limits
 * @return execution status; STATUS_OK on success, or an allocation error
 */
[[nodiscard]] static ExecStatus provider_advance(
    void* context,
    const Buffer* buffer,
    SyntaxBudget budget
) {
    return grammar_parse_advance(static_cast(GrammarParse*, context), buffer, budget.deadline_ns);
}

/**
 * forward provider collect calls to grammar_parse_collect using the bound registry.
 *
 * @param context parse handle pointer stored inside HighlightProvider
 * @param buffer non-null buffer supplying source bytes
 * @param range half-open byte range to highlight
 * @return status and borrowed span slice
 */
[[nodiscard]] static HighlightCollectResult provider_collect(
    void* context,
    const Buffer* buffer,
    ByteRange range
) {
    GrammarParse* parse = static_cast(GrammarParse*, context);
    if (!grammar_parse_is_active(parse)) {
        return (HighlightCollectResult){ .status = STATUS_OK };
    }
    if (parse->bound_registry == nullptr) {
        return (HighlightCollectResult){ .status = STATUS_ERR_INVALID };
    }
    GrammarSpanList list = { 0 };
    ExecStatus status = grammar_parse_collect(parse, parse->bound_registry, buffer, range, &list);
    return (HighlightCollectResult){
        .status = status,
        .spans = list.spans,
        .count = list.count,
    };
}

/**
 * forward provider reset calls to grammar_parse_reset.
 *
 * @param context parse handle pointer stored inside HighlightProvider
 */
static void provider_reset(void* context) {
    grammar_parse_reset(static_cast(GrammarParse*, context));
}

static const HighlightProviderVtable GRAMMAR_PROVIDER_VTABLE = {
    .want = provider_want,
    .want_all = provider_want_all,
    .has_work = provider_has_work,
    .is_clean = provider_is_clean,
    .advance = provider_advance,
    .collect = provider_collect,
    .reset = provider_reset,
};

/**
 * adapt parse to the generic HighlightProvider interface.
 *
 * @param parse non-null parse handle remaining live while provider is used
 * @return highlight provider view bound to parse
 */
[[nodiscard]] HighlightProvider grammar_parse_as_provider(GrammarParse* parse) {
    assert(parse != nullptr);
    return (HighlightProvider){ .vtable = &GRAMMAR_PROVIDER_VTABLE, .context = parse };
}

/**
 * forward buffer change notifications to grammar_parse_on_changes using bound_buffer.
 *
 * @param context parse handle pointer stored inside BufferObserver
 * @param changes non-null change set applied to the bound buffer
 */
static void observer_on_changes(void* context, const ChangeSet* changes) {
    GrammarParse* parse = static_cast(GrammarParse*, context);
    if (parse->bound_buffer == nullptr) {
        return;
    }
    static_cast(void, grammar_parse_on_changes(parse, parse->bound_buffer, changes));
}

/**
 * forward buffer undo notifications to grammar_parse_on_undo_steps using bound_buffer.
 *
 * @param context parse handle pointer stored inside BufferObserver
 * @param steps undo step sequence applied to the bound buffer
 * @param count number of entries in steps
 */
static void observer_on_undo_steps(void* context, const UndoStep* steps, u64 count) {
    GrammarParse* parse = static_cast(GrammarParse*, context);
    if (parse->bound_buffer == nullptr) {
        return;
    }
    static_cast(void, grammar_parse_on_undo_steps(parse, parse->bound_buffer, steps, count));
}

static const BufferObserverVtable GRAMMAR_OBSERVER_VTABLE = {
    .on_changes = observer_on_changes,
    .on_undo_steps = observer_on_undo_steps,
    .on_saved = nullptr,
};

/**
 * adapt parse to the BufferObserver interface using bound registry and buffer references.
 *
 * @param parse non-null parse handle remaining live while observer is registered
 * @return buffer observer view bound to parse
 */
[[nodiscard]] BufferObserver grammar_parse_as_observer(GrammarParse* parse) {
    assert(parse != nullptr);
    return (BufferObserver){ .vtable = &GRAMMAR_OBSERVER_VTABLE, .context = parse };
}
