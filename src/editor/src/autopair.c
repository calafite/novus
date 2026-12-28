/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-28
 */
#include "editor/autopair.h"

#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/allocator.h"
#include "core/byte_buffer.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/insert.h"
#include "editor/words.h"
#include "workspace_internal.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "text/utf8.h"

#include <assert.h>

constexpr u64 INDENT_SCAN_MAX = 256;
constexpr u32 UNIT_WIDTH_MAX = 32;

typedef enum : u8 {
    PLAN_PLAIN = 0,
    PLAN_PAIR,
    PLAN_SKIP,
} TypePlan;

typedef struct {
    u8 prev;
    u8 next;
    bool has_prev;
    bool has_next;
} Around;

typedef struct {
    ByteBuffer* blob;
    ByteBuffer* spans;
    ByteBuffer* slices;
} Texts;

typedef struct {
    u64 pairs_made;
    u64 skips;
} TypeCounts;

typedef struct {
    Texts texts;
    ByteBuffer* plans;
    TypeCounts counts;
} TypeState;

/**
 * builds the fallback set of bracket and quote delimiter pairs used when no
 * language-specific configuration is active.
 *
 * @return populated default delimiter pair table.
 */
static LangPairs default_pairs(void) {
    static const u8 OPEN[] = { '(', '[', '{', '"', '\'', '`' };
    static const u8 CLOSE[] = { ')', ']', '}', '"', '\'', '`' };
    LangPairs pairs = { 0 };
    for (u32 index = 0; index < sizeof(OPEN); index += 1U) {
        [[maybe_unused]] const bool added = langconf_pairs_add(&pairs, OPEN[index], CLOSE[index]);
        assert(added);
    }
    return pairs;
}

/**
 * returns the active delimiter pair configuration for the buffer slot, falling
 * back to built-in defaults when none is configured.
 *
 * @param edit active edit context, must not be null.
 * @return active delimiter pair table.
 */
static LangPairs pairs_of(const EditCtx* edit) {
    assert(edit != nullptr);

    if (edit->slot->pairs.set) {
        return edit->slot->pairs;
    }
    return default_pairs();
}

/**
 * finds the index of an opening delimiter byte in the pair table.
 *
 * @param pairs delimiter pair table to search, must not be null.
 * @param byte candidate opening delimiter byte.
 * @return zero-based pair index if found, or negative one when absent.
 */
static i32 find_open(const LangPairs* pairs, u8 byte) {
    assert(pairs != nullptr);

    for (u8 index = 0; index < pairs->count; index += 1U) {
        if (pairs->open[index] == byte) {
            return static_cast(i32, index);
        }
    }
    return -1;
}

/**
 * reports whether a byte matches any configured closing delimiter.
 *
 * @param pairs delimiter pair table to search, must not be null.
 * @param byte candidate closing delimiter byte.
 * @return true when the byte is registered as a closer.
 */
static bool is_closer(const LangPairs* pairs, u8 byte) {
    assert(pairs != nullptr);

    for (u8 index = 0; index < pairs->count; index += 1U) {
        if (pairs->close[index] == byte) {
            return true;
        }
    }
    return false;
}

/**
 * reports whether a byte is horizontal whitespace or a line terminator.
 *
 * @param byte byte value to classify.
 * @return true for space, tab, newline, or carriage return.
 */
static bool is_blank_or_eol(u8 byte) {
    switch (byte) {
    case ' ':
    case '\t':
    case '\n':
    case '\r':
        return true;
    default:
        return false;
    }
}

/**
 * reports whether a byte is horizontal indentation whitespace.
 *
 * @param byte byte value to classify.
 * @return true for space or tab.
 */
static bool is_indent_byte(u8 byte) {
    return byte == ' ' || byte == '\t';
}

/**
 * reads the bytes immediately preceding and following a cursor offset, marking
 * each side absent at buffer boundaries or on read failure.
 *
 * @param edit active edit context, must not be null.
 * @param head byte offset to inspect.
 * @return adjacent bytes and validity flags around the offset.
 */
static Around around_head(const EditCtx* edit, u64 head) {
    assert(edit != nullptr);

    Around around = { 0 };
    const u64 total = buffer_total_bytes(edit->buf);
    const bool has_prev_pos = head > 0 && head <= total;
    if (has_prev_pos) {
        around.has_prev = buffer_read(edit->buf, head - 1U, 1, &around.prev) == STATUS_OK;
    }
    const bool has_next_pos = head < total;
    if (has_next_pos) {
        around.has_next = buffer_read(edit->buf, head, 1, &around.next) == STATUS_OK;
    }
    return around;
}

/**
 * reports whether a symmetric quote delimiter should auto-pair given its
 * surrounding bytes. suppresses pairing inside or immediately after words and
 * before non-delimiter text.
 *
 * @param pairs active delimiter pair table, must not be null.
 * @param around bytes immediately adjacent to the cursor.
 * @return true when inserting a matching closing quote is appropriate.
 */
static bool quote_may_pair(const LangPairs* pairs, Around around) {
    assert(pairs != nullptr);

    const bool next_ok =
        !around.has_next || is_blank_or_eol(around.next) || is_closer(pairs, around.next);
    const bool prev_ok = !around.has_prev || !word_is_byte(around.prev);
    return next_ok && prev_ok;
}

/**
 * determines whether typing a delimiter at a cursor position should insert it
 * plainly, insert a balanced pair, or skip over an existing closer.
 *
 * @param pairs active delimiter pair table, must not be null.
 * @param typed ascii delimiter byte typed by the user.
 * @param around bytes immediately adjacent to the cursor.
 * @return edit action to perform for this cursor.
 */
static TypePlan plan_for(const LangPairs* pairs, u8 typed, Around around) {
    assert(pairs != nullptr);

    const bool can_skip = is_closer(pairs, typed) && around.has_next && around.next == typed;
    if (can_skip) {
        return PLAN_SKIP;
    }
    const i32 index = find_open(pairs, typed);
    if (index < 0) {
        return PLAN_PLAIN;
    }
    const bool is_quote = pairs->close[index] == typed;
    if (!is_quote || quote_may_pair(pairs, around)) {
        return PLAN_PAIR;
    }
    return PLAN_PLAIN;
}

/**
 * opens an undo edit group on the buffer slot if one is not already active.
 *
 * @param edit active edit context, must not be null.
 * @return success when a group is open, or an undo group initialization error.
 */
[[nodiscard]] static ExecStatus ensure_group(EditCtx* edit) {
    assert(edit != nullptr);

    if (edit->slot->group_open) {
        return STATUS_OK;
    }
    return ed_group_begin(edit);
}

/**
 * reports whether at least one selection exists and every active selection is
 * non-empty.
 *
 * @param edit active edit context, must not be null.
 * @return true when all cursors hold non-empty selections.
 */
static bool all_selected(const EditCtx* edit) {
    assert(edit != nullptr);

    const Selection* items = sel_set_items(edit->view->sel);
    const u64 count = sel_set_count(edit->view->sel);
    for (u64 index = 0; index < count; index += 1U) {
        if (sel_is_empty(items[index])) {
            return false;
        }
    }
    return count > 0;
}

/**
 * inserts opening and closing delimiter bytes around all active selections
 * inside a single undo group.
 *
 * @param edit active edit context, must not be null.
 * @param open opening delimiter byte to insert before each selection.
 * @param close closing delimiter byte to insert after each selection.
 * @return success on completion, or the first group or sweep edit error.
 */
[[nodiscard]] static ExecStatus apply_surround(EditCtx* edit, u8 open, u8 close) {
    assert(edit != nullptr);

    ExecStatus status = ensure_group(edit);
    if (status != STATUS_OK) {
        return status;
    }
    const ByteSlice open_text = slice_from_parts(&open, 1);
    status = ed_sweep(edit, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, &open_text, 1);
    if (status != STATUS_OK) {
        return status;
    }
    const ByteSlice close_text = slice_from_parts(&close, 1);
    return ed_sweep(edit, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_AFTER }, &close_text, 1);
}

/**
 * wraps every active selection with an opening and closing delimiter byte and
 * unconditionally clears the select-mode surround flag.
 *
 * @param edit active edit context, must not be null.
 * @param open opening delimiter byte to insert before each selection.
 * @param close closing delimiter byte to insert after each selection.
 * @return success on completion, or the first group or sweep edit error.
 */
[[nodiscard]] static ExecStatus surround_selected(EditCtx* edit, u8 open, u8 close) {
    assert(edit != nullptr);

    const ExecStatus status = apply_surround(edit, open, close);
    edit->ws->modal.insert_from_select = false;
    return status;
}

/**
 * initializes an empty multi-slice text builder.
 *
 * @param texts builder storage to initialize, must not be null.
 */
static void texts_destroy(Texts* texts) {
    assert(texts != nullptr);

    byte_buffer_destroy(texts->blob);
    texts->blob = nullptr;
    byte_buffer_destroy(texts->spans);
    texts->spans = nullptr;
    byte_buffer_destroy(texts->slices);
    texts->slices = nullptr;
}

/**
 * initializes an empty multi-slice text builder.
 *
 * @param texts builder storage to initialize, must not be null.
 * @param allocator allocator used for builder buffers.
 * @return success on allocation, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus texts_init(Texts* texts, Allocator allocator) {
    assert(texts != nullptr);

    *texts = (Texts){ 0 };
    ExecStatus status = byte_buffer_create(allocator, 0, &texts->blob);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &texts->spans);
    }
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &texts->slices);
    }
    if (status != STATUS_OK) {
        texts_destroy(texts);
    }
    return status;
}

/**
 * returns the current byte offset in the builder blob to start a new entry.
 *
 * @param texts builder storage to inspect, must not be null.
 * @return starting byte offset for the next slice.
 */
static u64 texts_begin(const Texts* texts) {
    assert(texts != nullptr);

    return byte_buffer_length(texts->blob);
}

/**
 * records a completed span from the starting offset to the current blob end.
 *
 * @param texts builder storage to update, must not be null.
 * @param offset starting byte offset previously returned for this entry.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus texts_end(Texts* texts, u64 offset) {
    assert(texts != nullptr);
    const u64 blob_len = byte_buffer_length(texts->blob);
    assert(offset <= blob_len);

    const ByteSpan span = { .off = offset, .len = blob_len - offset };
    return byte_buffer_append(
        texts->spans,
        slice_from_parts(reinterpret_cast(const u8*, &span), static_cast(u64, sizeof(span)))
    );
}

/**
 * materializes byte slices pointing into the contiguous blob for all recorded
 * spans after all appends have finished.
 *
 * @param texts builder storage whose slice array will be populated, must not be null.
 * @return success on allocation, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus texts_slices(Texts* texts) {
    assert(texts != nullptr);

    const u64 count = byte_buffer_length(texts->spans) / static_cast(u64, sizeof(ByteSpan));
    const ExecStatus status =
        byte_buffer_resize(texts->slices, count * static_cast(u64, sizeof(ByteSlice)));
    if (status != STATUS_OK) {
        return status;
    }
    const ByteSpan* spans = reinterpret_cast(
        const ByteSpan*, reinterpret_cast(const void*, byte_buffer_data(texts->spans))
    );
    ByteSlice* slices = reinterpret_cast(
        ByteSlice*, reinterpret_cast(void*, byte_buffer_mutable_data(texts->slices))
    );
    const u8* blob_data = byte_buffer_data(texts->blob);
    for (u64 index = 0; index < count; index += 1U) {
        slices[index] = slice_from_parts(blob_data + spans[index].off, spans[index].len);
    }
    return STATUS_OK;
}

/**
 * finalizes built replacement slices, ensures an open undo group, and applies
 * a single before-cursor insertion sweep across all active selections.
 *
 * @param edit active edit context, must not be null.
 * @param texts populated multi-slice builder, must not be null.
 * @param count number of active selections matching the built slices.
 * @return success on completion, or the first slice, group, or sweep error.
 */
[[nodiscard]] static ExecStatus sweep_texts(EditCtx* edit, Texts* texts, u64 count) {
    assert(edit != nullptr);
    assert(texts != nullptr);

    ExecStatus status = texts_slices(texts);
    if (status != STATUS_OK) {
        return status;
    }
    status = ensure_group(edit);
    if (status != STATUS_OK) {
        return status;
    }
    return ed_sweep(
        edit, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP },
        reinterpret_cast(
            const ByteSlice*, reinterpret_cast(const void*, byte_buffer_data(texts->slices))
        ),
        count
    );
}

/**
 * normalizes the selection set and resets cursor goal columns after direct
 * cursor head adjustments.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] static ExecStatus finish_selections(EditCtx* edit) {
    assert(edit != nullptr);

    const ExecStatus status = sel_set_normalize(edit->view->sel);
    if (status != STATUS_OK) {
        return status;
    }
    return ed_reset_goals(edit);
}

/**
 * appends the replacement bytes for one cursor's pairing plan and records its
 * span.
 *
 * @param texts multi-slice builder receiving the insertion text, must not be null.
 * @param pairs active delimiter pair table, must not be null.
 * @param typed ascii byte typed by the user.
 * @param plan action selected for this cursor.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus append_plan(
    Texts* texts,
    const LangPairs* pairs,
    u8 typed,
    TypePlan plan
) {
    assert(texts != nullptr);
    assert(pairs != nullptr);

    const u64 offset = texts_begin(texts);
    switch (plan) {
    case PLAN_SKIP:
        break;
    case PLAN_PLAIN: {
        const ExecStatus status = byte_buffer_append(texts->blob, slice_from_parts(&typed, 1));
        if (status != STATUS_OK) {
            return status;
        }
        break;
    }
    case PLAN_PAIR: {
        ExecStatus status = byte_buffer_append(texts->blob, slice_from_parts(&typed, 1));
        if (status != STATUS_OK) {
            return status;
        }
        const i32 open_index = find_open(pairs, typed);
        assert(open_index >= 0);
        const u8 close = pairs->close[open_index];
        status = byte_buffer_append(texts->blob, slice_from_parts(&close, 1));
        if (status != STATUS_OK) {
            return status;
        }
        break;
    }
    }
    return texts_end(texts, offset);
}

/**
 * computes per-cursor delimiter actions, builds the corresponding replacement
 * slices, and counts created pairs and skipped closers.
 *
 * @param edit active edit context, must not be null.
 * @param typed ascii delimiter byte typed by the user.
 * @param pairs active delimiter pair table, must not be null.
 * @param state scratch storage and counters for planned insertions, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus plan_types(
    const EditCtx* edit,
    u8 typed,
    const LangPairs* pairs,
    TypeState* state
) {
    assert(edit != nullptr);
    assert(pairs != nullptr);
    assert(state != nullptr);

    const Selection* items = sel_set_items(edit->view->sel);
    const u64 count = sel_set_count(edit->view->sel);
    const ExecStatus resize_status = byte_buffer_resize(state->plans, count);
    if (resize_status != STATUS_OK) {
        return resize_status;
    }

    u8* plan_bytes = byte_buffer_mutable_data(state->plans);
    for (u64 index = 0; index < count; index += 1U) {
        const TypePlan plan = plan_for(pairs, typed, around_head(edit, items[index].head));
        plan_bytes[index] = static_cast(u8, plan);
        const ExecStatus entry_status = append_plan(&state->texts, pairs, typed, plan);
        if (entry_status != STATUS_OK) {
            return entry_status;
        }
        switch (plan) {
        case PLAN_PAIR:
            state->counts.pairs_made += 1U;
            break;
        case PLAN_SKIP:
            state->counts.skips += 1U;
            break;
        case PLAN_PLAIN:
            break;
        }
    }
    return STATUS_OK;
}

/**
 * adjusts cursor head positions after sweeping typed pairs or skips so each
 * cursor lands inside newly inserted pairs or past skipped closers.
 *
 * @param edit active edit context, must not be null.
 * @param plans array of per-cursor action bytes, must not be null.
 * @param count expected number of cursors matching the plan array.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] static ExecStatus adjust_heads(EditCtx* edit, const u8* plans, u64 count) {
    assert(edit != nullptr);
    assert(plans != nullptr);

    if (sel_set_count(edit->view->sel) != count) {
        return STATUS_OK;
    }
    Selection* items = sel_set_items_mut(edit->view->sel);
    for (u64 index = 0; index < count; index += 1U) {
        switch (static_cast(TypePlan, plans[index])) {
        case PLAN_PAIR:
            assert(items[index].head >= 1U);
            items[index].head -= 1U;
            break;
        case PLAN_SKIP:
            items[index].head += 1U;
            break;
        case PLAN_PLAIN:
            break;
        }
    }
    return finish_selections(edit);
}

/**
 * executes per-cursor delimiter planning, applies the text sweep when needed,
 * and updates cursor positions for created pairs and skipped closers.
 *
 * @param edit active edit context, must not be null.
 * @param typed ascii delimiter byte typed by the user.
 * @param pairs active delimiter pair table, must not be null.
 * @param state initialized scratch storage for planning, must not be null.
 * @return success on completion, or the first allocation, sweep, or selection error.
 */
[[nodiscard]] static ExecStatus apply_types(
    EditCtx* edit,
    u8 typed,
    const LangPairs* pairs,
    TypeState* state
) {
    assert(edit != nullptr);
    assert(pairs != nullptr);
    assert(state != nullptr);

    ExecStatus status = plan_types(edit, typed, pairs, state);
    if (status != STATUS_OK) {
        return status;
    }

    const u64 count = sel_set_count(edit->view->sel);
    const bool has_insertions = state->counts.skips < count;
    if (has_insertions) {
        status = sweep_texts(edit, &state->texts, count);
        if (status != STATUS_OK) {
            return status;
        }
    }

    const bool moved = state->counts.pairs_made > 0 || state->counts.skips > 0;
    if (!moved) {
        return STATUS_OK;
    }
    return adjust_heads(edit, byte_buffer_data(state->plans), count);
}

/**
 * plans and applies per-cursor delimiter typing across all active selections
 * while guaranteeing cleanup of temporary planning buffers.
 *
 * @param edit active edit context, must not be null.
 * @param typed ascii delimiter byte typed by the user.
 * @param pairs active delimiter pair table, must not be null.
 * @return success on completion, or the first allocation, sweep, or selection error.
 */
[[nodiscard]] static ExecStatus type_each(EditCtx* edit, u8 typed, const LangPairs* pairs) {
    assert(edit != nullptr);
    assert(pairs != nullptr);

    Allocator allocator = edit->ws->allocator;
    TypeState state = { 0 };
    ExecStatus status = texts_init(&state.texts, allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &state.plans);
    }
    if (status == STATUS_OK) {
        status = apply_types(edit, typed, pairs, &state);
    }

    byte_buffer_destroy(state.plans);
    texts_destroy(&state.texts);
    return status;
}

/**
 * inserts a typed scalar across all active cursors while applying automatic
 * pair balancing, closer skipping, and select-mode surrounding.
 *
 * @param edit active edit context, must not be null.
 * @param scalar unicode scalar value typed by the user.
 * @return success on completion, or an insertion or selection update error.
 */
[[nodiscard]] ExecStatus autopair_type(EditCtx* edit, u32 scalar) {
    assert(edit != nullptr);

    const bool bypass = !edit->ws->options.auto_pairs || scalar >= 0x80U;
    if (bypass) {
        u8 plain[4];
        const u8 length = utf8_encode(scalar, plain);
        return ins_text(edit, slice_from_parts(plain, length));
    }

    const u8 typed = static_cast(u8, scalar);
    const LangPairs pairs = pairs_of(edit);
    const i32 index = find_open(&pairs, typed);
    const bool can_surround =
        edit->ws->modal.insert_from_select && index >= 0 && all_selected(edit);
    if (can_surround) {
        return surround_selected(edit, typed, pairs.close[index]);
    }

    const bool plain_ascii = index < 0 && !is_closer(&pairs, typed);
    if (plain_ascii) {
        return ins_text(edit, slice_from_parts(&typed, 1));
    }
    return type_each(edit, typed, &pairs);
}

/**
 * reports whether automatic pairing is enabled and the given cursor offset
 * sits directly between a configured opening delimiter and its matching closer.
 *
 * @param edit active edit context, must not be null.
 * @param head byte offset of the cursor to inspect.
 * @return true when the offset is immediately enclosed by a matching pair.
 */
bool autopair_enclosed(const EditCtx* edit, u64 head) {
    assert(edit != nullptr);

    if (!edit->ws->options.auto_pairs) {
        return false;
    }
    const Around around = around_head(edit, head);
    if (!around.has_prev || !around.has_next) {
        return false;
    }
    const LangPairs pairs = pairs_of(edit);
    const i32 index = find_open(&pairs, around.prev);
    return index >= 0 && pairs.close[index] == around.next;
}

/**
 * reports whether two delimiter bytes form a configured bracket pair eligible
 * for multi-line newline expansion.
 *
 * @param pairs active delimiter pair table, must not be null.
 * @param open byte immediately before the cursor.
 * @param close byte immediately after the cursor.
 * @return true for matching parenthesis, square bracket, or curly brace pairs.
 */
static bool is_bracket_pair(const LangPairs* pairs, u8 open, u8 close) {
    assert(pairs != nullptr);

    switch (open) {
    case '(':
    case '[':
    case '{':
        break;
    default:
        return false;
    }
    const i32 index = find_open(pairs, open);
    return index >= 0 && pairs->close[index] == close;
}

/**
 * copies leading spaces and tabs on the cursor's line up to the scan cap.
 *
 * @param edit active edit context, must not be null.
 * @param head cursor byte offset on the target line.
 * @param output destination buffer of at least indent scan cap bytes, must not be null.
 * @return number of leading indentation bytes written to the destination buffer.
 */
static u64 leading_indent(const EditCtx* edit, u64 head, u8* output) {
    assert(edit != nullptr);
    assert(output != nullptr);

    u64 line = 0;
    u64 line_start = 0;
    if (buffer_line_at(edit->buf, head, &line, &line_start) != STATUS_OK) {
        return 0;
    }
    assert(head >= line_start);
    const u64 take = min_u64(head - line_start, INDENT_SCAN_MAX);
    if (buffer_read(edit->buf, line_start, take, output) != STATUS_OK) {
        return 0;
    }
    u64 length = 0;
    while (length < take && is_indent_byte(output[length])) {
        length += 1U;
    }
    return length;
}

/**
 * produces one indentation step as either a tab or spaces according to buffer
 * indentation settings.
 *
 * @param edit active edit context, must not be null.
 * @param storage scratch buffer used when expanding indentation to spaces, must not be null.
 * @return byte slice representing one indentation level.
 */
static ByteSlice indent_unit(const EditCtx* edit, u8* storage) {
    assert(edit != nullptr);
    assert(storage != nullptr);

    static const u8 TAB[] = { '\t' };
    const Workspace* workspace = edit->ws;
    if (!ws_buffer_expandtab(workspace, edit->slot)) {
        return slice_from_parts(TAB, 1);
    }
    const u32 raw_width = ws_indent_width(workspace, edit->slot, edit->view->cfg.tabstop);
    const u32 width = min_u32(raw_width, UNIT_WIDTH_MAX);
    core_memset(storage, ' ', width);
    return slice_from_parts(storage, width);
}

/**
 * appends a leading indentation prefix to a heap buffer when non-empty.
 *
 * @param buffer target byte buffer, must not be null.
 * @param indent indentation prefix bytes, required when byte length is nonzero.
 * @param length byte length of the indentation prefix.
 * @return success on append or empty prefix, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus append_indent(ByteBuffer* buffer, const u8* indent, u64 length) {
    assert(buffer != nullptr);
    assert(length == 0 || indent != nullptr);

    if (length == 0) {
        return STATUS_OK;
    }
    return byte_buffer_append(buffer, slice_from_parts(indent, length));
}

/**
 * appends either a single newline or an expanded two-line indented block into
 * the multi-slice builder.
 *
 * @param texts multi-slice builder receiving the line break text, must not be null.
 * @param indent outer line indentation prefix bytes, required when byte length is nonzero.
 * @param indent_length byte length of the outer indentation prefix.
 * @param unit single indentation step appended to the inner line.
 * @param expand true to open an indented inner line before the closing line.
 * @return success on completion, or an allocation error.
 */
[[nodiscard]] static ExecStatus append_line_break(
    Texts* texts,
    const u8* indent,
    u64 indent_length,
    ByteSlice unit,
    bool expand
) {
    assert(texts != nullptr);
    assert(indent_length == 0 || indent != nullptr);

    static const u8 LF = '\n';
    ExecStatus status = byte_buffer_append(texts->blob, slice_from_parts(&LF, 1));
    if (status != STATUS_OK || !expand) {
        return status;
    }
    status = append_indent(texts->blob, indent, indent_length);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_append(texts->blob, unit);
    if (status != STATUS_OK) {
        return status;
    }
    status = byte_buffer_append(texts->blob, slice_from_parts(&LF, 1));
    if (status != STATUS_OK) {
        return status;
    }
    return append_indent(texts->blob, indent, indent_length);
}

/**
 * plans line break insertions across all active cursors, expanding matching
 * bracket pairs into indented inner lines and recording cursor rewind offsets.
 *
 * @param edit active edit context, must not be null.
 * @param pairs active delimiter pair table, must not be null.
 * @param texts multi-slice builder receiving line break text, must not be null.
 * @param back output array of byte rewind offsets per cursor, must not be null.
 * @param expanded output count of bracket-expanded cursors, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus plan_newlines(
    const EditCtx* edit,
    const LangPairs* pairs,
    Texts* texts,
    ByteBuffer* back,
    u64* expanded
) {
    assert(edit != nullptr);
    assert(pairs != nullptr);
    assert(texts != nullptr);
    assert(back != nullptr);
    assert(expanded != nullptr);

    const Selection* items = sel_set_items(edit->view->sel);
    const u64 count = sel_set_count(edit->view->sel);
    const ExecStatus resize_status =
        byte_buffer_resize(back, count * static_cast(u64, sizeof(u64)));
    if (resize_status != STATUS_OK) {
        return resize_status;
    }

    u8 unit_storage[UNIT_WIDTH_MAX];
    const ByteSlice unit = indent_unit(edit, unit_storage);
    u64* back_by = reinterpret_cast(u64*, reinterpret_cast(void*, byte_buffer_mutable_data(back)));

    for (u64 index = 0; index < count; index += 1U) {
        const u64 head = items[index].head;
        const Around around = around_head(edit, head);
        const bool expand =
            around.has_prev && around.has_next && is_bracket_pair(pairs, around.prev, around.next);
        u8 indent[INDENT_SCAN_MAX];
        u64 indent_length = 0;
        const u8* indent_ptr = nullptr;
        if (expand) {
            indent_length = leading_indent(edit, head, indent);
            indent_ptr = indent;
        }
        const u64 offset = texts_begin(texts);

        ExecStatus status = append_line_break(texts, indent_ptr, indent_length, unit, expand);
        if (status != STATUS_OK) {
            return status;
        }
        status = texts_end(texts, offset);
        if (status != STATUS_OK) {
            return status;
        }
        if (expand) {
            back_by[index] = 1U + indent_length;
            *expanded += 1U;
        } else {
            back_by[index] = 0U;
        }
    }
    return STATUS_OK;
}

/**
 * rewinds cursor heads back onto the newly opened inner line for every cursor
 * whose newline insertion expanded between brackets.
 *
 * @param edit active edit context, must not be null.
 * @param back_by array of byte rewind offsets per cursor, must not be null.
 * @param count expected number of cursors matching the rewind array.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] static ExecStatus rewind_heads(EditCtx* edit, const u64* back_by, u64 count) {
    assert(edit != nullptr);
    assert(back_by != nullptr);

    if (sel_set_count(edit->view->sel) != count) {
        return STATUS_OK;
    }
    Selection* items = sel_set_items_mut(edit->view->sel);
    for (u64 index = 0; index < count; index += 1U) {
        assert(items[index].head >= back_by[index]);
        items[index].head -= back_by[index];
    }
    return finish_selections(edit);
}

/**
 * executes newline planning, sweeps the built line breaks into the buffer, and
 * rewinds expanded cursors onto their indented inner lines.
 *
 * @param edit active edit context, must not be null.
 * @param pairs active delimiter pair table, must not be null.
 * @param texts initialized scratch text builder, must not be null.
 * @param back initialized scratch buffer for cursor rewind offsets, must not be null.
 * @return success on completion, or the first allocation, sweep, or selection error.
 */
[[nodiscard]] static ExecStatus run_newline(
    EditCtx* edit,
    const LangPairs* pairs,
    Texts* texts,
    ByteBuffer* back
) {
    assert(edit != nullptr);
    assert(pairs != nullptr);
    assert(texts != nullptr);
    assert(back != nullptr);

    u64 expanded = 0;
    ExecStatus status = plan_newlines(edit, pairs, texts, back, &expanded);
    if (status != STATUS_OK) {
        return status;
    }

    const u64 count = sel_set_count(edit->view->sel);
    status = sweep_texts(edit, texts, count);
    if (status != STATUS_OK || expanded == 0) {
        return status;
    }
    return rewind_heads(
        edit, reinterpret_cast(const u64*, reinterpret_cast(const void*, byte_buffer_data(back))),
        count
    );
}

/**
 * inserts a newline across all active cursors, opening an indented inner line
 * when a cursor sits between matching brackets with automatic pairing enabled.
 *
 * @param edit active edit context, must not be null.
 * @return success on completion, or an insertion or selection update error.
 */
[[nodiscard]] ExecStatus autopair_newline(EditCtx* edit) {
    assert(edit != nullptr);

    static const u8 LF = '\n';
    if (!edit->ws->options.auto_pairs) {
        return ins_text(edit, slice_from_parts(&LF, 1));
    }

    const LangPairs pairs = pairs_of(edit);
    Allocator allocator = edit->ws->allocator;
    Texts texts = { 0 };
    ByteBuffer* back = nullptr;
    ExecStatus status = texts_init(&texts, allocator);
    if (status == STATUS_OK) {
        status = byte_buffer_create(allocator, 0, &back);
    }
    if (status == STATUS_OK) {
        status = run_newline(edit, &pairs, &texts, back);
    }

    byte_buffer_destroy(back);
    texts_destroy(&texts);
    return status;
}
