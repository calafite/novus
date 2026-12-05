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

static LangPairs default_pairs(void) {
    static const uint8_t OPEN[] = { '(', '[', '{', '"', '\'', '`' };
    static const uint8_t CLOSE[] = { ')', ']', '}', '"', '\'', '`' };
    LangPairs pairs = { 0 };
    for (uint32_t i = 0; i < sizeof(OPEN); i += 1U) {
        bool added = langconf_pairs_add(&pairs, OPEN[i], CLOSE[i]);
        assert(added);
        (void)added;
    }
    return pairs;
}

static LangPairs pairs_of(const EditCtx* ed) {
    return ed->slot->pairs.set ? ed->slot->pairs : default_pairs();
}

static int32_t find_open(const LangPairs* pairs, uint8_t byte) {
    for (uint8_t i = 0; i < pairs->count; i += 1U) {
        if (pairs->open[i] == byte) {
            return (int32_t)i;
        }
    }
    return -1;
}

static bool is_closer(const LangPairs* pairs, uint8_t byte) {
    for (uint8_t i = 0; i < pairs->count; i += 1U) {
        if (pairs->close[i] == byte) {
            return true;
        }
    }
    return false;
}

static bool is_blank_or_eol(uint8_t byte) {
    return byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r';
}

typedef struct {
    uint8_t prev;
    uint8_t next;
    bool has_prev;
    bool has_next;
} Around;

static Around around_head(const EditCtx* ed, uint64_t head) {
    Around around = { 0 };
    uint64_t total = buffer_total_bytes(ed->buf);
    if (head > 0 && head <= total) {
        around.has_prev = buffer_read(ed->buf, head - 1U, 1, &around.prev) == STATUS_OK;
    }
    if (head < total) {
        around.has_next = buffer_read(ed->buf, head, 1, &around.next) == STATUS_OK;
    }
    return around;
}

static bool quote_may_pair(const LangPairs* pairs, Around around) {
    bool next_ok = !around.has_next || is_blank_or_eol(around.next)
        || is_closer(pairs, around.next);
    bool prev_ok = !around.has_prev || !word_is_byte(around.prev);
    return next_ok && prev_ok;
}

static TypePlan plan_for(const LangPairs* pairs, uint8_t typed, Around around) {
    if (is_closer(pairs, typed) && around.has_next && around.next == typed) {
        return PLAN_SKIP;
    }
    int32_t index = find_open(pairs, typed);
    if (index < 0) {
        return PLAN_PLAIN;
    }
    bool quote = pairs->close[index] == typed;
    return !quote || quote_may_pair(pairs, around) ? PLAN_PAIR : PLAN_PLAIN;
}

static ExecStatus ensure_group(EditCtx* ed) {
    return ed->slot->group_open ? STATUS_OK : ed_group_begin(ed);
}

static bool all_selected(const EditCtx* ed) {
    const Selection* items = sel_set_items(&ed->view->sel);
    uint64_t count = sel_set_count(&ed->view->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        if (sel_is_empty(items[i])) {
            return false;
        }
    }
    return count > 0;
}

static ExecStatus surround_selected(EditCtx* ed, uint8_t open, uint8_t close) {
    ExecStatus st = ensure_group(ed);
    ByteSlice open_text = slice_from_parts(&open, 1);
    ByteSlice close_text = slice_from_parts(&close, 1);
    if (st == STATUS_OK) {
        st = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP }, &open_text, 1);
    }
    if (st == STATUS_OK) {
        st = ed_sweep(ed, (SelEditSpec){ SEL_EDIT_INSERT_AFTER, SEL_LAND_AFTER }, &close_text, 1);
    }
    ed->ws->insert_from_select = false;
    return st;
}

typedef struct {
    HeapBuf blob;
    HeapBuf spans;
    HeapBuf slices;
} Texts;

static void texts_init(Texts* texts) {
    heap_buf_init(&texts->blob);
    heap_buf_init(&texts->spans);
    heap_buf_init(&texts->slices);
}

static void texts_destroy(Texts* texts) {
    heap_buf_destroy(&texts->blob);
    heap_buf_destroy(&texts->spans);
    heap_buf_destroy(&texts->slices);
}

static uint64_t texts_begin(const Texts* texts) {
    return texts->blob.len;
}

static ExecStatus texts_end(Texts* texts, uint64_t off) {
    ByteSpan span = { .off = off, .len = texts->blob.len - off };
    return heap_buf_append(&texts->spans, &span, (uint64_t)sizeof(span));
}

static ExecStatus texts_slices(Texts* texts) {
    uint64_t count = texts->spans.len / (uint64_t)sizeof(ByteSpan);
    ExecStatus st = heap_buf_resize(&texts->slices, count * (uint64_t)sizeof(ByteSlice));
    const ByteSpan* spans = (const ByteSpan*)texts->spans.data;
    ByteSlice* out = (ByteSlice*)texts->slices.data;
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        out[i] = slice_from_parts(texts->blob.data + spans[i].off, spans[i].len);
    }
    return st;
}

static ExecStatus type_each(EditCtx* ed, uint8_t typed, const LangPairs* pairs) {
    uint64_t count = sel_set_count(&ed->view->sel);
    Texts texts = { 0 };
    HeapBuf plans = { 0 };
    texts_init(&texts);
    heap_buf_init(&plans);
    ExecStatus st = heap_buf_resize(&plans, count);
    uint64_t pairs_made = 0;
    uint64_t skips = 0;
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        uint64_t head = sel_set_items(&ed->view->sel)[i].head;
        TypePlan plan = plan_for(pairs, typed, around_head(ed, head));
        plans.data[i] = (uint8_t)plan;
        uint64_t off = texts_begin(&texts);
        st = STATUS_OK;
        if (plan != PLAN_SKIP) {
            st = heap_buf_append(&texts.blob, &typed, 1);
        }
        if (plan == PLAN_PAIR && st == STATUS_OK) {
            uint8_t close = pairs->close[find_open(pairs, typed)];
            st = heap_buf_append(&texts.blob, &close, 1);
        }
        st = st == STATUS_OK ? texts_end(&texts, off) : st;
        pairs_made += plan == PLAN_PAIR ? 1U : 0U;
        skips += plan == PLAN_SKIP ? 1U : 0U;
    }
    if (st == STATUS_OK) {
        st = texts_slices(&texts);
    }
    if (st == STATUS_OK && skips < count) {
        st = ensure_group(ed);
        if (st == STATUS_OK) {
            st = ed_sweep(
                ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP },
                (const ByteSlice*)texts.slices.data, count
            );
        }
    }
    bool moved = pairs_made > 0 || skips > 0;
    if (st == STATUS_OK && moved && sel_set_count(&ed->view->sel) == count) {
        Selection* items = sel_set_items_mut(&ed->view->sel);
        for (uint64_t i = 0; i < count; i += 1U) {
            items[i].head -= plans.data[i] == PLAN_PAIR ? 1U : 0U;
            items[i].head += plans.data[i] == PLAN_SKIP ? 1U : 0U;
        }
        st = sel_set_normalize(&ed->view->sel);
        st = st == STATUS_OK ? ed_reset_goals(ed) : st;
    }
    heap_buf_destroy(&plans);
    texts_destroy(&texts);
    return st;
}

[[nodiscard]] ExecStatus autopair_type(EditCtx* ed, uint32_t scalar) {
    uint8_t plain[4];
    if (!ed->ws->options.auto_pairs || scalar >= 0x80U) {
        uint8_t len = utf8_encode(scalar, plain);
        return ins_text(ed, slice_from_parts(plain, len));
    }
    uint8_t typed = (uint8_t)scalar;
    LangPairs pairs = pairs_of(ed);
    int32_t index = find_open(&pairs, typed);
    if (ed->ws->insert_from_select && index >= 0 && all_selected(ed)) {
        return surround_selected(ed, typed, pairs.close[index]);
    }
    if (index < 0 && !is_closer(&pairs, typed)) {
        return ins_text(ed, slice_from_parts(&typed, 1));
    }
    return type_each(ed, typed, &pairs);
}

bool autopair_enclosed(const EditCtx* ed, uint64_t head) {
    if (!ed->ws->options.auto_pairs) {
        return false;
    }
    Around around = around_head(ed, head);
    if (!around.has_prev || !around.has_next) {
        return false;
    }
    LangPairs pairs = pairs_of(ed);
    int32_t index = find_open(&pairs, around.prev);
    return index >= 0 && pairs.close[index] == around.next;
}

static bool is_bracket_pair(const LangPairs* pairs, uint8_t open, uint8_t close) {
    int32_t index = find_open(pairs, open);
    bool bracket = open == '(' || open == '[' || open == '{';
    return bracket && index >= 0 && pairs->close[index] == close;
}

static uint64_t leading_indent(const EditCtx* ed, uint64_t head, uint8_t* out) {
    uint64_t line = 0;
    uint64_t line_start = 0;
    if (buffer_byte_to_line(ed->buf, head, &line, &line_start) != STATUS_OK) {
        return 0;
    }
    uint64_t take = min_u64(head - line_start, INDENT_SCAN_MAX);
    if (buffer_read(ed->buf, line_start, take, out) != STATUS_OK) {
        return 0;
    }
    uint64_t len = 0;
    while (len < take && (out[len] == ' ' || out[len] == '\t')) {
        len += 1U;
    }
    return len;
}

static ByteSlice indent_unit(const EditCtx* ed, uint8_t* storage) {
    static const uint8_t TAB[] = { '\t' };
    const Workspace* ws = ed->ws;
    if (!ws_buffer_expandtab(ws, ed->slot)) {
        return slice_from_parts(TAB, 1);
    }
    uint32_t width = ws_buffer_indent_width(ws, ed->slot, ed->view->cfg.tabstop);
    width = min_u32(width, UNIT_WIDTH_MAX);
    core_memset(storage, ' ', width);
    return slice_from_parts(storage, width);
}

static ExecStatus append_line_break(Texts* texts, const uint8_t* indent, uint64_t indent_len,
                                    ByteSlice unit, bool expand) {
    static const uint8_t LF = '\n';
    ExecStatus st = heap_buf_append(&texts->blob, &LF, 1);
    if (!expand) {
        return st;
    }
    if (st == STATUS_OK && indent_len > 0) {
        st = heap_buf_append(&texts->blob, indent, indent_len);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&texts->blob, unit.ptr, unit.len);
    }
    if (st == STATUS_OK) {
        st = heap_buf_append(&texts->blob, &LF, 1);
    }
    if (st == STATUS_OK && indent_len > 0) {
        st = heap_buf_append(&texts->blob, indent, indent_len);
    }
    return st;
}

[[nodiscard]] ExecStatus autopair_newline(EditCtx* ed) {
    static const uint8_t LF = '\n';
    if (!ed->ws->options.auto_pairs) {
        return ins_text(ed, slice_from_parts(&LF, 1));
    }
    LangPairs pairs = pairs_of(ed);
    uint64_t count = sel_set_count(&ed->view->sel);
    Texts texts = { 0 };
    HeapBuf back = { 0 };
    texts_init(&texts);
    heap_buf_init(&back);
    uint8_t unit_storage[UNIT_WIDTH_MAX];
    ByteSlice unit = indent_unit(ed, unit_storage);
    ExecStatus st = heap_buf_resize(&back, count * (uint64_t)sizeof(uint64_t));
    uint64_t expanded = 0;
    uint64_t* back_by = (uint64_t*)back.data;
    for (uint64_t i = 0; st == STATUS_OK && i < count; i += 1U) {
        uint64_t head = sel_set_items(&ed->view->sel)[i].head;
        Around around = around_head(ed, head);
        bool expand = around.has_prev && around.has_next
            && is_bracket_pair(&pairs, around.prev, around.next);
        uint8_t indent[INDENT_SCAN_MAX];
        uint64_t indent_len = expand ? leading_indent(ed, head, indent) : 0;
        uint64_t off = texts_begin(&texts);
        st = append_line_break(&texts, indent, indent_len, unit, expand);
        st = st == STATUS_OK ? texts_end(&texts, off) : st;
        back_by[i] = expand ? 1U + indent_len : 0U;
        expanded += expand ? 1U : 0U;
    }
    if (st == STATUS_OK) {
        st = texts_slices(&texts);
    }
    if (st == STATUS_OK) {
        st = ensure_group(ed);
    }
    if (st == STATUS_OK) {
        st = ed_sweep(
            ed, (SelEditSpec){ SEL_EDIT_INSERT_BEFORE, SEL_LAND_KEEP },
            (const ByteSlice*)texts.slices.data, count
        );
    }
    if (st == STATUS_OK && expanded > 0 && sel_set_count(&ed->view->sel) == count) {
        Selection* items = sel_set_items_mut(&ed->view->sel);
        for (uint64_t i = 0; i < count; i += 1U) {
            items[i].head -= back_by[i];
        }
        st = sel_set_normalize(&ed->view->sel);
        st = st == STATUS_OK ? ed_reset_goals(ed) : st;
    }
    heap_buf_destroy(&back);
    texts_destroy(&texts);
    return st;
}
