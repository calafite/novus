/*
 * author: Walter Linhares
 * created: 2026-10-18
 * modified: 2026-12-28
 */
#pragma once

#include "buffer/buffer.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/mem.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "render.h"
#include "ui/theme.h"
#include "workspace_internal.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "term/input.h"
#include "text/grapheme.h"
#include "text/utf8.h"
#include "ui/ui_options.h"
#include "selection_test_util.h"
#include "test_harness.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

constexpr uint16_t FX_ROWS = 8;
constexpr uint16_t FX_COLS = 40;
constexpr uint64_t FX_SECOND_NS = 1000000000ULL;

typedef struct {
    Workspace* ws;
    Arena* frame;
    CellGrid* grid;
    uint64_t now;
    RenderCursor cursor;
} Fx;

static inline View* fx_view(Fx* fx) {
    return ws_focused_view(fx->ws);
}

static inline const View* fx_view_c(const Fx* fx) {
    return ws_focused_view_const(fx->ws);
}

static inline BufferSlot* fx_slot(Fx* fx) {
    return ws_focused_buffer(fx->ws);
}

static inline Buffer* fx_buf(Fx* fx) {
    return ws_focused_buffer(fx->ws)->buf;
}

static inline const Buffer* fx_buf_c(const Fx* fx) {
    return ws_focused_buffer_const(fx->ws)->buf;
}

/* The plain look the editor had before the modern presentation, which most tests pin. */
static inline void fx_pin_classic_look(Workspace* ws) {
    ws->options.ui = ui_options_classic();
    ws->options.layout.relative_line_numbers = false;
    theme_reset_terminal(ws->theme);
    ws->options.auto_pairs = false;
    ws->options.auto_completion = false;
    ws_relayout(ws);
}

static inline void fx_init_sized(Fx* fx, const char* text, uint16_t rows, uint16_t cols) {
    *fx = (Fx){ .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx->frame) == STATUS_OK);
    TEST_ASSERT(
        ws_create(allocator_heap(), fx->frame, (WsOpenSpec){ .rows = rows, .cols = cols }, &fx->ws)
        == STATUS_OK
    );
    fx_pin_classic_look(fx->ws);
    fx_view(fx)->cfg.show_line_numbers = false;
    fx_view(fx)->cfg.wordwrap = false;
    ByteSlice src = slice_from_cstr(text);
    if (src.len > 0) {
        TEST_ASSERT(
            buffer_apply_edit(fx_buf(fx), (BufferApplySpec){ .text = src }, nullptr) == STATUS_OK
        );
        uint64_t first = grapheme_next_break(src, 0);
        TEST_ASSERT(sel_set_assign_single(fx_view(fx)->sel, fwd(0, first)) == STATUS_OK);
        buffer_mark_saved(fx_buf(fx));
    }
    TEST_ASSERT(goal_cols_reset(&fx_view(fx)->goals, 1) == STATUS_OK);
    TEST_ASSERT(cell_grid_create(allocator_heap(), rows, cols, &fx->grid) == STATUS_OK);
}

static inline void fx_init(Fx* fx, const char* text) {
    fx_init_sized(fx, text, FX_ROWS, FX_COLS);
}

static inline void fx_destroy(Fx* fx) {
    cell_grid_destroy(fx->grid);
    fx->grid = nullptr;
    ws_destroy(fx->ws);
    fx->ws = nullptr;
    arena_destroy(fx->frame);
    fx->frame = nullptr;
}

static inline void fx_send(Fx* fx, InputEvent ev) {
    arena_reset(fx->frame);
    ExecStatus st = editor_handle_event(fx->ws, &ev, fx->now, fx->frame);
    if (st != STATUS_OK) {
        fprintf(
            stderr, "editor_handle_event status %" PRIu32 " (event kind %" PRIu32 ")\n",
            (uint32_t)st, (uint32_t)ev.kind
        );
    }
    TEST_ASSERT(st == STATUS_OK);
}

static inline void fx_key(Fx* fx, KeyCode code, uint8_t mods, uint32_t codepoint) {
    fx_send(
        fx, (InputEvent){
                .kind = INPUT_EVENT_KEY,
                .as.key = {
                    .code = code,
                    .mods = mods,
                    .codepoint = codepoint,
                },
            }
    );
}

typedef struct {
    const char* name;
    KeyCode code;
    uint8_t mods;
    uint32_t codepoint;
} NamedKey;

static inline bool fx_named_key(const char* name, uint64_t len, NamedKey* out) {
    static const NamedKey TABLE[] = {
        { "Esc", KEY_ESC, 0, 0 },
        { "CR", KEY_ENTER, 0, 0 },
        { "Tab", KEY_TAB, 0, 0 },
        { "BS", KEY_BACKSPACE, 0, 0 },
        { "Del", KEY_DELETE, 0, 0 },
        { "Left", KEY_LEFT, 0, 0 },
        { "Right", KEY_RIGHT, 0, 0 },
        { "Up", KEY_UP, 0, 0 },
        { "Down", KEY_DOWN, 0, 0 },
        { "Home", KEY_HOME, 0, 0 },
        { "End", KEY_END, 0, 0 },
        { "PgUp", KEY_PAGE_UP, 0, 0 },
        { "PgDn", KEY_PAGE_DOWN, 0, 0 },
        { "F2", KEY_F2, 0, 0 },
        { "lt", KEY_CODEPOINT, 0, '<' },
        { "C-c", KEY_CODEPOINT, KEY_MOD_CTRL, 'c' },
        { "C-s", KEY_CODEPOINT, KEY_MOD_CTRL, 's' },
        { "C-q", KEY_CODEPOINT, KEY_MOD_CTRL, 'q' },
        { "C-w", KEY_CODEPOINT, KEY_MOD_CTRL, 'w' },
        { "C-n", KEY_CODEPOINT, KEY_MOD_CTRL, 'n' },
        { "C-p", KEY_CODEPOINT, KEY_MOD_CTRL, 'p' },
        { "C-x", KEY_CODEPOINT, KEY_MOD_CTRL, 'x' },
        { "C-o", KEY_CODEPOINT, KEY_MOD_CTRL, 'o' },
        { "C-v", KEY_CODEPOINT, KEY_MOD_CTRL, 'v' },
        { "A-;", KEY_CODEPOINT, KEY_MOD_ALT, ';' },
        { "A-C", KEY_CODEPOINT, KEY_MOD_ALT, 'C' },
        { "A-K", KEY_CODEPOINT, KEY_MOD_ALT, 'K' },
        { "A-o", KEY_CODEPOINT, KEY_MOD_ALT, 'o' },
        { "A-i", KEY_CODEPOINT, KEY_MOD_ALT, 'i' },
    };
    for (uint64_t i = 0; i < sizeof(TABLE) / sizeof(TABLE[0]); i += 1U) {
        if (strlen(TABLE[i].name) == len && memcmp(TABLE[i].name, name, len) == 0) {
            *out = TABLE[i];
            return true;
        }
    }
    return false;
}

/* Sends keys written as text; `<Name>` spells special keys (see fx_named_key). */
static inline void keys(Fx* fx, const char* script) {
    ByteSlice src = slice_from_cstr(script);
    uint64_t pos = 0;
    while (pos < src.len) {
        if (src.ptr[pos] == '<' && pos + 1 < src.len) {
            uint64_t close = pos + 1;
            while (close < src.len && src.ptr[close] != '>') {
                close += 1;
            }
            NamedKey named = { 0 };
            const char* name = (const char*)src.ptr + pos + 1;
            if (close < src.len && fx_named_key(name, close - pos - 1U, &named)) {
                fx_key(fx, named.code, named.mods, named.codepoint);
                pos = close + 1U;
                continue;
            }
        }
        TextToken tok = { 0 };
        TEST_ASSERT(utf8_decode_next(src, pos, &tok));
        fx_key(fx, KEY_CODEPOINT, 0, tok.codepoint);
        pos += tok.byte_len;
    }
}

static inline void fx_paste(Fx* fx, const char* text) {
    fx_send(fx, (InputEvent){ .kind = INPUT_EVENT_PASTE_START });
    fx_send(
        fx, (InputEvent){
                .kind = INPUT_EVENT_PASTE_CHUNK,
                .as.data = { .bytes = slice_from_cstr(text) },
            }
    );
    fx_send(fx, (InputEvent){ .kind = INPUT_EVENT_PASTE_END });
}

static inline void fx_set(Fx* fx, const Selection* sels, uint64_t count, uint64_t primary) {
    sel_set_clear(fx_view(fx)->sel);
    for (uint64_t i = 0; i < count; i += 1U) {
        TEST_ASSERT(sel_set_push(fx_view(fx)->sel, sels[i]) == STATUS_OK);
    }
    if (count > 0U) {
        sel_set_set_primary(fx_view(fx)->sel, primary);
    }
    TEST_ASSERT(sel_set_normalize(fx_view(fx)->sel) == STATUS_OK);
    TEST_ASSERT(goal_cols_reset(&fx_view(fx)->goals, count) == STATUS_OK);
}

#define FX_SET(fx, primary, ...) \
    do { \
        const Selection fx_sels_[] = { __VA_ARGS__ }; \
        fx_set(fx, fx_sels_, sizeof(fx_sels_) / sizeof(Selection), primary); \
    } while (0)

static inline void fx_expect_text_at(uint32_t line, const Fx* fx, const char* expected) {
    expect_text_at(line, fx_buf_c(fx), expected);
}

#define FX_TEXT(fx, expected) fx_expect_text_at((uint32_t)__LINE__, fx, expected)

#define FX_SELS(fx, ...) \
    do { \
        const Selection fx_want_[] = { __VA_ARGS__ }; \
        expect_set_at( \
            (uint32_t)__LINE__, fx_view_c(fx)->sel, fx_want_, sizeof(fx_want_) / sizeof(Selection) \
        ); \
    } while (0)

static inline void fx_render(Fx* fx) {
    arena_reset(fx->frame);
    TEST_ASSERT(render_workspace(fx->ws, fx->grid, fx->frame, &fx->cursor) == STATUS_OK);
}

static inline bool fx_cell_is(const Fx* fx, uint16_t row, uint16_t col, const char* expect) {
    const Cell* cell = cell_grid_at(fx->grid, row, col);
    return slice_eq(cell_grid_cell_bytes(fx->grid, cell), slice_from_cstr(expect));
}

static inline bool fx_row_starts_with(const Fx* fx, uint16_t row, const char* expect) {
    ByteSlice want = slice_from_cstr(expect);
    for (uint64_t i = 0; i < want.len; i += 1U) {
        char one[2] = { (char)want.ptr[i], 0 };
        if (!fx_cell_is(fx, row, u16_from_u64(i), one)) {
            return false;
        }
    }
    return true;
}

static inline bool fx_status_contains(const Fx* fx, const char* needle) {
    uint8_t row[512];
    uint64_t len = 0;
    uint16_t last = u16_from_u32((uint32_t)fx->ws->view_dims.rows - 1U);
    for (uint16_t c = 0; c < fx->ws->view_dims.cols; c += 1U) {
        ByteSlice b = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, last, c));
        if (b.len == 1 && len < sizeof(row)) {
            row[len] = b.ptr[0];
            len += 1U;
        }
    }
    ByteSlice hay = slice_from_parts(row, len);
    ByteSlice want = slice_from_cstr(needle);
    for (uint64_t i = 0; i + want.len <= hay.len; i += 1U) {
        if (slice_eq(slice_sub(hay, i, i + want.len), want)) {
            return true;
        }
    }
    return false;
}

static inline bool fx_reg_is(const Fx* fx, RegId id, uint64_t index, const char* expect) {
    if (index >= reg_count(&fx->ws->regs, id)) {
        return false;
    }
    return slice_eq(reg_value(&fx->ws->regs, id, index), slice_from_cstr(expect));
}

static inline RegId fx_reg(char name) {
    RegId id = REG_DEFAULT;
    TEST_ASSERT(reg_from_char((uint32_t)name, &id));
    return id;
}

static inline bool fx_message_is(const Fx* fx, const char* expect) {
    return slice_eq(
        slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len),
        slice_from_cstr(expect)
    );
}
