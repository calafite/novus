/*
 * author: Walter Linhares
 * created: 2026-12-04
 * modified: 2026-12-10
 */
#include "editor/autopair.h"

#include "buffer/buffer.h"
#include "config/langconf.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor/edit_ops.h"
#include "editor/editor.h"
#include "editor/insert.h"
#include "editor/words.h"
#include "editor/workspace.h"
#include "selection/edit.h"
#include "selection/selection.h"
#include "text/utf8.h"

#include <assert.h>
#include <stdint.h>

constexpr uint64_t INDENT_SCAN_MAX = 256;
constexpr uint32_t UNIT_WIDTH_MAX = 32;

typedef enum : uint8_t {
    PLAN_PLAIN = 0,
    PLAN_PAIR,
    PLAN_SKIP,
} TypePlan;

typedef struct {
    uint8_t prev;
    uint8_t next;
    bool has_prev;
    bool has_next;
} Around;

typedef struct {
    HeapBuf blob;
    HeapBuf spans;
    HeapBuf slices;
} Texts;

typedef struct {
    uint64_t pairs_made;
    uint64_t skips;
} TypeCounts;

/**
 * builds the fallback set of bracket and quote delimiter pairs used when no
 * language-specific configuration is active.
 *
 * @return populated default delimiter pair table.
 */
static LangPairs default_pairs(void) {
    static const uint8_t OPEN[] = { '(', '[', '{', '"', '\'', '`' };
    static const uint8_t CLOSE[] = { ')', ']', '}', '"', '\'', '`' };
    LangPairs pairs = { 0 };
    for (uint32_t index = 0; index < sizeof(OPEN); index += 1U) {
        const bool added = langconf_pairs_add(&pairs, OPEN[index], CLOSE[index]);
        assert(added);
        (void)added;
    }
    return pairs;
}

/**
 * returns the active delimiter pair configuration for the buffer slot, falling
 * back to built-in defaults when none is configured.
 *
 * @param ed active edit context, must not be null.
 * @return active delimiter pair table.
 */
static LangPairs pairs_of(const EditCtx* ed) {
    assert(ed != nullptr);

    return ed->slot->pairs.set ? ed->slot->pairs : default_pairs();
}

/**
 * finds the index of an opening delimiter byte in the pair table.
 *
 * @param pairs delimiter pair table to search, must not be null.
 * @param byte candidate opening delimiter byte.
 * @return zero-based pair index if found, or negative one when absent.
 */
static int32_t find_open(const LangPairs* pairs, uint8_t byte) {
    assert(pairs != nullptr);

    for (uint8_t index = 0; index < pairs->count; index += 1U) {
        if (pairs->open[index] == byte) {
            return (int32_t)index;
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
static bool is_closer(const LangPairs* pairs, uint8_t byte) {
    assert(pairs != nullptr);

    for (uint8_t index = 0; index < pairs->count; index += 1U) {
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
static bool is_blank_or_eol(uint8_t byte) {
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
 * reads the bytes immediately preceding and following a cursor offset, marking
 * each side absent at buffer boundaries or on read failure.
 *
 * @param ed active edit context, must not be null.
 * @param head byte offset to inspect.
 * @return adjacent bytes and validity flags around the offset.
 */
static Around around_head(const EditCtx* ed, uint64_t head) {
    assert(ed != nullptr);

    Around around = { 0 };
    const uint64_t total = buffer_total_bytes(ed->buf);
    const bool has_prev_pos = head > 0 && head <= total;
    if (has_prev_pos) {
        around.has_prev = buffer_read(ed->buf, head - 1U, 1, &around.prev) == STATUS_OK;
    }
    const bool has_next_pos = head < total;
    if (has_next_pos) {
        around.has_next = buffer_read(ed->buf, head, 1, &around.next) == STATUS_OK;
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
static TypePlan plan_for(const LangPairs* pairs, uint8_t typed, Around around) {
    assert(pairs != nullptr);

    const bool can_skip = is_closer(pairs, typed) && around.has_next && around.next == typed;
    if (can_skip) {
        return PLAN_SKIP;
    }
    const int32_t index = find_open(pairs, typed);
    if (index < 0) {
        return PLAN_PLAIN;
    }
    const bool is_quote = pairs->close[index] == typed;
    const bool should_pair = !is_quote || quote_may_pair(pairs, around);
    return should_pair ? PLAN_PAIR : PLAN_PLAIN;
}

/**
 * opens an undo edit group on the buffer slot if one is not already active.
 *
 * @param ed active edit context, must not be null.
 * @return success when a group is open, or an undo group initialization error.
 */
[[nodiscard]] static ExecStatus ensure_group(EditCtx* ed) {
    assert(ed != nullptr);

    return ed->slot->group_open ? STATUS_OK : ed_group_begin(ed);
}

/**
 * reports whether at least one selection exists and every active selection is
 * non-empty.
 *
 * @param ed active edit context, must not be null.
 * @return true when all cursors hold non-empty selections.
 */
static bool all_selected(const EditCtx* ed) {
    assert(ed != nullptr);

    const Selection* items = sel_set_items(&ed->view->sel);
    const uint64_t count = sel_set_count(&ed->view->sel);
    for (uint64_t index = 0; index < count; index += 1U) {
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
 * @param ed active edit context, must not be null.
 * @param open opening delimiter byte to insert before each selection.
 * @param close closing delimiter byte to insert after each selection.
 * @return success on completion, or the first group or sweep edit error.
 */
[[nodiscard]] static ExecStatus apply_surround(EditCtx* ed, uint8_t open, uint8_t close) {
    assert(ed != nullptr);

    ExecStatus status = ensure_group(ed);
    if (status != STATUS_OK) {
        return status;
    }
    const ByteSlice open_text = slice_from_parts(&open, 1);
    status = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, &open_text, 1);
    if (status != STATUS_OK) {
        return status;
    }
    const ByteSlice close_text = slice_from_parts(&close, 1);
    return ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_AFTER }, &close_text, 1);
}

/**
 * wraps every active selection with an opening and closing delimiter byte and
 * unconditionally clears the select-mode surround flag.
 *
 * @param ed active edit context, must not be null.
 * @param open opening delimiter byte to insert before each selection.
 * @param close closing delimiter byte to insert after each selection.
 * @return success on completion, or the first group or sweep edit error.
 */
[[nodiscard]] static ExecStatus surround_selected(EditCtx* ed, uint8_t open, uint8_t close) {
    assert(ed != nullptr);

    const ExecStatus status = apply_surround(ed, open, close);
    ed->ws->insert_from_select = false;
    return status;
}

/**
 * initializes an empty multi-slice text builder.
 *
 * @param texts builder storage to initialize, must not be null.
 */
static void texts_init(Texts* texts) {
    assert(texts != nullptr);

    heap_buf_init(&texts->blob);
    heap_buf_init(&texts->spans);
    heap_buf_init(&texts->slices);
}

/**
 * releases all heap buffers owned by a multi-slice text builder.
 *
 * @param texts builder storage to destroy, must not be null.
 */
static void texts_destroy(Texts* texts) {
    assert(texts != nullptr);

    heap_buf_destroy(&texts->blob);
    heap_buf_destroy(&texts->spans);
    heap_buf_destroy(&texts->slices);
}

/**
 * returns the current byte offset in the builder blob to start a new entry.
 *
 * @param texts builder storage to inspect, must not be null.
 * @return starting byte offset for the next slice.
 */
static uint64_t texts_begin(const Texts* texts) {
    assert(texts != nullptr);

    return texts->blob.len;
}

/**
 * records a completed span from the starting offset to the current blob end.
 *
 * @param texts builder storage to update, must not be null.
 * @param offset starting byte offset previously returned for this entry.
 * @return success on append, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus texts_end(Texts* texts, uint64_t offset) {
    assert(texts != nullptr);
    assert(offset <= texts->blob.len);

    const ByteSpan span = { .off = offset, .len = texts->blob.len - offset };
    return heap_buf_append(&texts->spans, &span, (uint64_t)sizeof(span));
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

    const uint64_t count = texts->spans.len / (uint64_t)sizeof(ByteSpan);
    const ExecStatus status = heap_buf_resize(&texts->slices, count * (uint64_t)sizeof(ByteSlice));
    if (status != STATUS_OK) {
        return status;
    }
    const ByteSpan* spans = (const ByteSpan*)texts->spans.data;
    ByteSlice* slices = (ByteSlice*)texts->slices.data;
    for (uint64_t index = 0; index < count; index += 1U) {
        slices[index] = slice_from_parts(texts->blob.data + spans[index].off, spans[index].len);
    }
    return STATUS_OK;
}

/**
 * finalizes built replacement slices, ensures an open undo group, and applies
 * a single before-cursor insertion sweep across all active selections.
 *
 * @param ed active edit context, must not be null.
 * @param texts populated multi-slice builder, must not be null.
 * @param count number of active selections matching the built slices.
 * @return success on completion, or the first slice, group, or sweep error.
 */
[[nodiscard]] static ExecStatus sweep_texts(EditCtx* ed, Texts* texts, uint64_t count) {
    assert(ed != nullptr);
    assert(texts != nullptr);

    ExecStatus status = texts_slices(texts);
    if (status != STATUS_OK) {
        return status;
    }
    status = ensure_group(ed);
    if (status != STATUS_OK) {
        return status;
    }
    return ed_sweep(
        ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP },
        (const ByteSlice*)texts->slices.data, count
    );
}

/**
 * normalizes the selection set and resets cursor goal columns after direct
 * cursor head adjustments.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] static ExecStatus finish_selections(EditCtx* ed) {
    assert(ed != nullptr);

    const ExecStatus status = sel_set_normalize(&ed->view->sel);
    if (status != STATUS_OK) {
        return status;
    }
    return ed_reset_goals(ed);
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
    uint8_t typed,
    TypePlan plan
) {
    assert(texts != nullptr);
    assert(pairs != nullptr);

    const uint64_t offset = texts_begin(texts);
    switch (plan) {
    case PLAN_SKIP:
        break;
    case PLAN_PLAIN: {
        const ExecStatus status = heap_buf_append(&texts->blob, &typed, 1);
        if (status != STATUS_OK) {
            return status;
        }
        break;
    }
    case PLAN_PAIR: {
        ExecStatus status = heap_buf_append(&texts->blob, &typed, 1);
        if (status != STATUS_OK) {
            return status;
        }
        const int32_t open_index = find_open(pairs, typed);
        assert(open_index >= 0);
        const uint8_t close = pairs->close[open_index];
        status = heap_buf_append(&texts->blob, &close, 1);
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
 * @param ed active edit context, must not be null.
 * @param typed ascii delimiter byte typed by the user.
 * @param pairs active delimiter pair table, must not be null.
 * @param texts multi-slice builder receiving planned insertions, must not be null.
 * @param plans output byte array of per-cursor action codes, must not be null.
 * @param counts output summary of pair and skip counts, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus plan_types(
    const EditCtx* ed,
    uint8_t typed,
    const LangPairs* pairs,
    Texts* texts,
    HeapBuf* plans,
    TypeCounts* counts
) {
    assert(ed != nullptr);
    assert(pairs != nullptr);
    assert(texts != nullptr);
    assert(plans != nullptr);
    assert(counts != nullptr);

    const Selection* items = sel_set_items(&ed->view->sel);
    const uint64_t count = sel_set_count(&ed->view->sel);
    const ExecStatus resize_status = heap_buf_resize(plans, count);
    if (resize_status != STATUS_OK) {
        return resize_status;
    }

    for (uint64_t index = 0; index < count; index += 1U) {
        const TypePlan plan = plan_for(pairs, typed, around_head(ed, items[index].head));
        plans->data[index] = (uint8_t)plan;
        const ExecStatus entry_status = append_plan(texts, pairs, typed, plan);
        if (entry_status != STATUS_OK) {
            return entry_status;
        }
        switch (plan) {
        case PLAN_PAIR:
            counts->pairs_made += 1U;
            break;
        case PLAN_SKIP:
            counts->skips += 1U;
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
 * @param ed active edit context, must not be null.
 * @param plans array of per-cursor action bytes, must not be null.
 * @param count expected number of cursors matching the plan array.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] static ExecStatus adjust_heads(EditCtx* ed, const uint8_t* plans, uint64_t count) {
    assert(ed != nullptr);
    assert(plans != nullptr);

    if (sel_set_count(&ed->view->sel) != count) {
        return STATUS_OK;
    }
    Selection* items = sel_set_items_mut(&ed->view->sel);
    for (uint64_t index = 0; index < count; index += 1U) {
        switch ((TypePlan)plans[index]) {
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
    return finish_selections(ed);
}

/**
 * executes per-cursor delimiter planning, applies the text sweep when needed,
 * and updates cursor positions for created pairs and skipped closers.
 *
 * @param ed active edit context, must not be null.
 * @param typed ascii delimiter byte typed by the user.
 * @param pairs active delimiter pair table, must not be null.
 * @param texts initialized scratch text builder, must not be null.
 * @param plans initialized scratch buffer for cursor plans, must not be null.
 * @return success on completion, or the first allocation, sweep, or selection error.
 */
[[nodiscard]] static ExecStatus apply_types(
    EditCtx* ed,
    uint8_t typed,
    const LangPairs* pairs,
    Texts* texts,
    HeapBuf* plans
) {
    assert(ed != nullptr);
    assert(pairs != nullptr);
    assert(texts != nullptr);
    assert(plans != nullptr);

    TypeCounts counts = { 0 };
    ExecStatus status = plan_types(ed, typed, pairs, texts, plans, &counts);
    if (status != STATUS_OK) {
        return status;
    }

    const uint64_t count = sel_set_count(&ed->view->sel);
    const bool has_insertions = counts.skips < count;
    if (has_insertions) {
        status = sweep_texts(ed, texts, count);
        if (status != STATUS_OK) {
            return status;
        }
    }

    const bool moved = counts.pairs_made > 0 || counts.skips > 0;
    if (!moved) {
        return STATUS_OK;
    }
    return adjust_heads(ed, plans->data, count);
}

/**
 * plans and applies per-cursor delimiter typing across all active selections
 * while guaranteeing cleanup of temporary planning buffers.
 *
 * @param ed active edit context, must not be null.
 * @param typed ascii delimiter byte typed by the user.
 * @param pairs active delimiter pair table, must not be null.
 * @return success on completion, or the first allocation, sweep, or selection error.
 */
[[nodiscard]] static ExecStatus type_each(EditCtx* ed, uint8_t typed, const LangPairs* pairs) {
    assert(ed != nullptr);
    assert(pairs != nullptr);

    Texts texts = { 0 };
    HeapBuf plans = { 0 };
    texts_init(&texts);
    heap_buf_init(&plans);

    const ExecStatus status = apply_types(ed, typed, pairs, &texts, &plans);

    heap_buf_destroy(&plans);
    texts_destroy(&texts);
    return status;
}

/**
 * inserts a typed scalar across all active cursors while applying automatic
 * pair balancing, closer skipping, and select-mode surrounding.
 *
 * @param ed active edit context, must not be null.
 * @param scalar unicode scalar value typed by the user.
 * @return success on completion, or an insertion or selection update error.
 */
[[nodiscard]] ExecStatus autopair_type(EditCtx* ed, uint32_t scalar) {
    assert(ed != nullptr);

    const bool bypass = !ed->ws->options.auto_pairs || scalar >= 0x80U;
    if (bypass) {
        uint8_t plain[4];
        const uint8_t length = utf8_encode(scalar, plain);
        return ins_text(ed, slice_from_parts(plain, length));
    }

    const uint8_t typed = (uint8_t)scalar;
    const LangPairs pairs = pairs_of(ed);
    const int32_t index = find_open(&pairs, typed);
    const bool can_surround = ed->ws->insert_from_select && index >= 0 && all_selected(ed);
    if (can_surround) {
        return surround_selected(ed, typed, pairs.close[index]);
    }

    const bool plain_ascii = index < 0 && !is_closer(&pairs, typed);
    if (plain_ascii) {
        return ins_text(ed, slice_from_parts(&typed, 1));
    }
    return type_each(ed, typed, &pairs);
}

/**
 * reports whether automatic pairing is enabled and the given cursor offset
 * sits directly between a configured opening delimiter and its matching closer.
 *
 * @param ed active edit context, must not be null.
 * @param head byte offset of the cursor to inspect.
 * @return true when the offset is immediately enclosed by a matching pair.
 */
bool autopair_enclosed(const EditCtx* ed, uint64_t head) {
    assert(ed != nullptr);

    if (!ed->ws->options.auto_pairs) {
        return false;
    }
    const Around around = around_head(ed, head);
    if (!around.has_prev || !around.has_next) {
        return false;
    }
    const LangPairs pairs = pairs_of(ed);
    const int32_t index = find_open(&pairs, around.prev);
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
static bool is_bracket_pair(const LangPairs* pairs, uint8_t open, uint8_t close) {
    assert(pairs != nullptr);

    switch (open) {
    case '(':
    case '[':
    case '{':
        break;
    default:
        return false;
    }
    const int32_t index = find_open(pairs, open);
    return index >= 0 && pairs->close[index] == close;
}

/**
 * copies leading spaces and tabs on the cursor's line up to the scan cap.
 *
 * @param ed active edit context, must not be null.
 * @param head cursor byte offset on the target line.
 * @param output destination buffer of at least indent scan cap bytes, must not be null.
 * @return number of leading indentation bytes written to the destination buffer.
 */
static uint64_t leading_indent(const EditCtx* ed, uint64_t head, uint8_t* output) {
    assert(ed != nullptr);
    assert(output != nullptr);

    uint64_t line = 0;
    uint64_t line_start = 0;
    if (buffer_byte_to_line(ed->buf, head, &line, &line_start) != STATUS_OK) {
        return 0;
    }
    assert(head >= line_start);
    const uint64_t take = min_u64(head - line_start, INDENT_SCAN_MAX);
    if (buffer_read(ed->buf, line_start, take, output) != STATUS_OK) {
        return 0;
    }
    uint64_t length = 0;
    while (length < take && (output[length] == ' ' || output[length] == '\t')) {
        length += 1U;
    }
    return length;
}

/**
 * produces one indentation step as either a tab or spaces according to buffer
 * indentation settings.
 *
 * @param ed active edit context, must not be null.
 * @param storage scratch buffer used when expanding indentation to spaces, must not be null.
 * @return byte slice representing one indentation level.
 */
static ByteSlice indent_unit(const EditCtx* ed, uint8_t* storage) {
    assert(ed != nullptr);
    assert(storage != nullptr);

    static const uint8_t TAB[] = { '\t' };
    const Workspace* workspace = ed->ws;
    if (!ws_buffer_expandtab(workspace, ed->slot)) {
        return slice_from_parts(TAB, 1);
    }
    const uint32_t raw_width = ws_buffer_indent_width(workspace, ed->slot, ed->view->cfg.tabstop);
    const uint32_t width = min_u32(raw_width, UNIT_WIDTH_MAX);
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
[[nodiscard]] static ExecStatus append_indent(
    HeapBuf* buffer,
    const uint8_t* indent,
    uint64_t length
) {
    assert(buffer != nullptr);
    assert(length == 0 || indent != nullptr);

    if (length == 0) {
        return STATUS_OK;
    }
    return heap_buf_append(buffer, indent, length);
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
    const uint8_t* indent,
    uint64_t indent_length,
    ByteSlice unit,
    bool expand
) {
    assert(texts != nullptr);
    assert(indent_length == 0 || indent != nullptr);

    static const uint8_t LF = '\n';
    ExecStatus status = heap_buf_append(&texts->blob, &LF, 1);
    if (status != STATUS_OK || !expand) {
        return status;
    }
    status = append_indent(&texts->blob, indent, indent_length);
    if (status != STATUS_OK) {
        return status;
    }
    status = heap_buf_append(&texts->blob, unit.ptr, unit.len);
    if (status != STATUS_OK) {
        return status;
    }
    status = heap_buf_append(&texts->blob, &LF, 1);
    if (status != STATUS_OK) {
        return status;
    }
    return append_indent(&texts->blob, indent, indent_length);
}

/**
 * plans line break insertions across all active cursors, expanding matching
 * bracket pairs into indented inner lines and recording cursor rewind offsets.
 *
 * @param ed active edit context, must not be null.
 * @param pairs active delimiter pair table, must not be null.
 * @param texts multi-slice builder receiving line break text, must not be null.
 * @param back output array of byte rewind offsets per cursor, must not be null.
 * @param expanded output count of bracket-expanded cursors, must not be null.
 * @return success on completion, or an out-of-memory error.
 */
[[nodiscard]] static ExecStatus plan_newlines(
    const EditCtx* ed,
    const LangPairs* pairs,
    Texts* texts,
    HeapBuf* back,
    uint64_t* expanded
) {
    assert(ed != nullptr);
    assert(pairs != nullptr);
    assert(texts != nullptr);
    assert(back != nullptr);
    assert(expanded != nullptr);

    const Selection* items = sel_set_items(&ed->view->sel);
    const uint64_t count = sel_set_count(&ed->view->sel);
    const ExecStatus resize_status = heap_buf_resize(back, count * (uint64_t)sizeof(uint64_t));
    if (resize_status != STATUS_OK) {
        return resize_status;
    }

    uint8_t unit_storage[UNIT_WIDTH_MAX];
    const ByteSlice unit = indent_unit(ed, unit_storage);
    uint64_t* back_by = (uint64_t*)back->data;

    for (uint64_t index = 0; index < count; index += 1U) {
        const uint64_t head = items[index].head;
        const Around around = around_head(ed, head);
        const bool expand =
            around.has_prev && around.has_next && is_bracket_pair(pairs, around.prev, around.next);
        uint8_t indent[INDENT_SCAN_MAX];
        const uint64_t indent_length = expand ? leading_indent(ed, head, indent) : 0;
        const uint64_t offset = texts_begin(texts);

        ExecStatus status =
            append_line_break(texts, expand ? indent : nullptr, indent_length, unit, expand);
        if (status != STATUS_OK) {
            return status;
        }
        status = texts_end(texts, offset);
        if (status != STATUS_OK) {
            return status;
        }
        back_by[index] = expand ? 1U + indent_length : 0U;
        *expanded += expand ? 1U : 0U;
    }
    return STATUS_OK;
}

/**
 * rewinds cursor heads back onto the newly opened inner line for every cursor
 * whose newline insertion expanded between brackets.
 *
 * @param ed active edit context, must not be null.
 * @param back_by array of byte rewind offsets per cursor, must not be null.
 * @param count expected number of cursors matching the rewind array.
 * @return success on completion, or a selection normalization error.
 */
[[nodiscard]] static ExecStatus rewind_heads(EditCtx* ed, const uint64_t* back_by, uint64_t count) {
    assert(ed != nullptr);
    assert(back_by != nullptr);

    if (sel_set_count(&ed->view->sel) != count) {
        return STATUS_OK;
    }
    Selection* items = sel_set_items_mut(&ed->view->sel);
    for (uint64_t index = 0; index < count; index += 1U) {
        assert(items[index].head >= back_by[index]);
        items[index].head -= back_by[index];
    }
    return finish_selections(ed);
}

/**
 * executes newline planning, sweeps the built line breaks into the buffer, and
 * rewinds expanded cursors onto their indented inner lines.
 *
 * @param ed active edit context, must not be null.
 * @param pairs active delimiter pair table, must not be null.
 * @param texts initialized scratch text builder, must not be null.
 * @param back initialized scratch buffer for cursor rewind offsets, must not be null.
 * @return success on completion, or the first allocation, sweep, or selection error.
 */
[[nodiscard]] static ExecStatus run_newline(
    EditCtx* ed,
    const LangPairs* pairs,
    Texts* texts,
    HeapBuf* back
) {
    assert(ed != nullptr);
    assert(pairs != nullptr);
    assert(texts != nullptr);
    assert(back != nullptr);

    uint64_t expanded = 0;
    ExecStatus status = plan_newlines(ed, pairs, texts, back, &expanded);
    if (status != STATUS_OK) {
        return status;
    }

    const uint64_t count = sel_set_count(&ed->view->sel);
    status = sweep_texts(ed, texts, count);
    if (status != STATUS_OK || expanded == 0) {
        return status;
    }
    return rewind_heads(ed, (const uint64_t*)back->data, count);
}

/**
 * inserts a newline across all active cursors, opening an indented inner line
 * when a cursor sits between matching brackets with automatic pairing enabled.
 *
 * @param ed active edit context, must not be null.
 * @return success on completion, or an insertion or selection update error.
 */
[[nodiscard]] ExecStatus autopair_newline(EditCtx* ed) {
    assert(ed != nullptr);

    static const uint8_t LF = '\n';
    if (!ed->ws->options.auto_pairs) {
        return ins_text(ed, slice_from_parts(&LF, 1));
    }

    const LangPairs pairs = pairs_of(ed);
    Texts texts = { 0 };
    HeapBuf back = { 0 };
    texts_init(&texts);
    heap_buf_init(&back);

    const ExecStatus status = run_newline(ed, &pairs, &texts, &back);

    heap_buf_destroy(&back);
    texts_destroy(&texts);
    return status;
}
