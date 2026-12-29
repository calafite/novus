/*
 * author: Walter Linhares
 * created: 2026-10-18
 * modified: 2026-12-29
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

constexpr u16 FX_ROWS = 8;
constexpr u16 FX_COLS = 40;
constexpr u64 FX_SECOND_NS = 1000000000ULL;

typedef struct {
    Workspace* ws;
    Arena* frame;
    CellGrid* grid;
    u64 now;
    RenderCursor cursor;
} Fx;

/**
 * return the focused view borrowed from the fixture workspace.
 *
 * @param fx initialized editor fixture
 * @return mutable focused view owned by the workspace
 */
static inline View* fx_view(Fx* fx) {
    return ws_focused_view(fx->ws);
}

/**
 * return the focused view as a read-only workspace borrow.
 *
 * @param fx initialized editor fixture
 * @return const focused view owned by the workspace
 */
static inline const View* fx_view_c(const Fx* fx) {
    return ws_focused_view_const(fx->ws);
}

/**
 * return the focused buffer slot borrowed from the fixture workspace.
 *
 * @param fx initialized editor fixture
 * @return mutable focused buffer slot owned by the workspace
 */
static inline BufferSlot* fx_slot(Fx* fx) {
    return ws_focused_buffer(fx->ws);
}

/**
 * return the focused buffer borrowed from the fixture workspace.
 *
 * @param fx initialized editor fixture
 * @return mutable focused buffer owned by its slot
 */
static inline Buffer* fx_buf(Fx* fx) {
    return ws_focused_buffer(fx->ws)->buf;
}

/**
 * return the focused buffer as a read-only workspace borrow.
 *
 * @param fx initialized editor fixture
 * @return const focused buffer owned by its slot
 */
static inline const Buffer* fx_buf_c(const Fx* fx) {
    return ws_focused_buffer_const(fx->ws)->buf;
}

/**
 * select the classic presentation and deterministic editing defaults for tests.
 *
 * @param workspace mutable workspace whose options and layout are updated
 */
static inline void fx_pin_classic_look(Workspace* workspace) {
    workspace->options.ui = ui_options_classic();
    workspace->options.layout.relative_line_numbers = false;
    theme_reset_terminal(workspace->theme);
    workspace->options.auto_pairs = false;
    workspace->options.auto_completion = false;
    ws_relayout(workspace);
}

/**
 * initialize an editor fixture with a sized grid and optional starting text.
 *
 * @param fx destination fixture receiving owned workspace, arena, and grid
 * @param text null-terminated initial text borrowed for this call
 * @param rows requested grid row count
 * @param cols requested grid column count
 */
static inline void fx_init_sized(Fx* fx, const char* text, u16 rows, u16 cols) {
    *fx = (Fx){ .now = FX_SECOND_NS };
    TEST_ASSERT(arena_create(1U << 16, &fx->frame) == STATUS_OK);
    TEST_ASSERT(
        ws_create(test_allocator(), fx->frame, (WsOpenSpec){ .rows = rows, .cols = cols }, &fx->ws)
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
        u64 first = grapheme_next_break(src, 0);
        TEST_ASSERT(sel_set_assign_single(fx_view(fx)->sel, fwd(0, first)) == STATUS_OK);
        buffer_mark_saved(fx_buf(fx));
    }
    TEST_ASSERT(goal_cols_reset(&fx_view(fx)->goals, 1) == STATUS_OK);
    TEST_ASSERT(cell_grid_create(test_allocator(), rows, cols, &fx->grid) == STATUS_OK);
}

/**
 * initialize a fixture using the shared default grid dimensions.
 *
 * @param fx destination fixture receiving initialized resources
 * @param text null-terminated initial text borrowed for this call
 */
static inline void fx_init(Fx* fx, const char* text) {
    fx_init_sized(fx, text, FX_ROWS, FX_COLS);
}

/**
 * destroy fixture-owned grid, workspace, and frame arena in dependency order.
 *
 * @param fx initialized fixture whose owned resources are released
 */
static inline void fx_destroy(Fx* fx) {
    cell_grid_destroy(fx->grid);
    fx->grid = nullptr;
    ws_destroy(fx->ws);
    fx->ws = nullptr;
    arena_destroy(fx->frame);
    fx->frame = nullptr;
}

/**
 * deliver one event to the editor and abort the test when handling fails.
 *
 * @param fx initialized fixture receiving the event
 * @param ev event value copied into the editor handler
 */
static inline void fx_send(Fx* fx, InputEvent ev) {
    arena_reset(fx->frame);
    ExecStatus st = editor_handle_event(fx->ws, &ev, fx->now, fx->frame);
    if (st != STATUS_OK) {
        fprintf(
            stderr, "editor_handle_event status %" PRIu32 " (event kind %" PRIu32 ")\n",
            static_cast(u32, st), static_cast(u32, ev.kind)
        );
    }
    TEST_ASSERT(st == STATUS_OK);
}

/**
 * send one key event with the supplied code, modifiers, and codepoint.
 *
 * @param fx initialized fixture receiving the key
 * @param code key identity
 * @param mods modifier bitset
 * @param codepoint associated Unicode codepoint
 */
static inline void fx_key(Fx* fx, KeyCode code, u8 mods, u32 codepoint) {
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
    u8 mods;
    u32 codepoint;
} NamedKey;

/**
 * resolve a named test key without changing the caller's output on a miss.
 *
 * @param name borrowed key-name bytes
 * @param name_len exact byte count of the name
 * @param out destination updated on a match
 * @return true when the complete name is recognized
 */
static inline bool fx_named_key(const char* name, u64 name_len, NamedKey* out) {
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
    for (u64 index = 0; index < sizeof(TABLE) / sizeof(TABLE[0]); index += 1U) {
        if (strlen(TABLE[index].name) != name_len) {
            continue;
        }
        if (memcmp(TABLE[index].name, name, name_len) != 0) {
            continue;
        }
        *out = TABLE[index];
        return true;
    }
    return false;
}

/**
 * send keys encoded as UTF-8 text, with angle-bracket names for special keys.
 *
 * @param fx initialized fixture receiving decoded key events
 * @param script borrowed UTF-8 key sequence
 */
static inline void keys(Fx* fx, const char* script) {
    ByteSlice src = slice_from_cstr(script);
    u64 pos = 0;
    while (pos < src.len) {
        if (src.ptr[pos] == '<' && pos + 1 < src.len) {
            u64 close = pos + 1;
            while (close < src.len && src.ptr[close] != '>') {
                close += 1;
            }
            NamedKey named = { 0 };
            const char* name = reinterpret_cast(const char*, src.ptr) + pos + 1;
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

/**
 * send a complete paste sequence containing the supplied null-terminated text.
 *
 * @param fx initialized fixture receiving paste events
 * @param text borrowed paste contents
 */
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

/**
 * replace fixture selections, normalize them, and reset vertical goals.
 *
 * @param fx initialized fixture whose selection set is updated
 * @param sels borrowed array of selection values
 * @param count number of entries in sels
 * @param primary index selected as primary when count is nonzero
 */
static inline void fx_set(Fx* fx, const Selection* sels, u64 count, u64 primary) {
    sel_set_clear(fx_view(fx)->sel);
    for (u64 index = 0; index < count; index += 1U) {
        TEST_ASSERT(sel_set_push(fx_view(fx)->sel, sels[index]) == STATUS_OK);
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

/**
 * compare fixture text at the supplied source line for assertion reporting.
 *
 * @param line source line used to identify an assertion failure
 * @param fx initialized fixture whose buffer is inspected
 * @param expected null-terminated expected text
 */
static inline void fx_expect_text_at(u32 line, const Fx* fx, const char* expected) {
    expect_text_at(line, fx_buf_c(fx), expected);
}

#define FX_TEXT(fx, expected) fx_expect_text_at(static_cast(u32, __LINE__), fx, expected)

#define FX_SELS(fx, ...) \
    do { \
        const Selection fx_want_[] = { __VA_ARGS__ }; \
        expect_set_at( \
            static_cast(u32, __LINE__), fx_view_c(fx)->sel, fx_want_, \
            sizeof(fx_want_) / sizeof(Selection) \
        ); \
    } while (0)

/**
 * render the fixture workspace into its owned cell grid.
 *
 * @param fx initialized fixture whose grid is replaced with current output
 */
static inline void fx_render(Fx* fx) {
    arena_reset(fx->frame);
    TEST_ASSERT(render_workspace(fx->ws, fx->grid, fx->frame, &fx->cursor) == STATUS_OK);
}

/**
 * compare one rendered cell with the supplied null-terminated text.
 *
 * @param fx rendered fixture whose grid is inspected
 * @param row zero-based grid row
 * @param column zero-based grid column
 * @param expect expected cell bytes
 * @return true when the cell bytes exactly match expect
 */
static inline bool fx_cell_is(const Fx* fx, u16 row, u16 column, const char* expect) {
    const Cell* cell = cell_grid_at(fx->grid, row, column);
    return slice_eq(cell_grid_cell_bytes(fx->grid, cell), slice_from_cstr(expect));
}

/**
 * check whether consecutive rendered cells begin with the expected bytes.
 *
 * @param fx rendered fixture whose grid is inspected
 * @param row zero-based grid row
 * @param expect null-terminated expected prefix
 * @return true when every expected byte occupies its matching cell
 */
static inline bool fx_row_starts_with(const Fx* fx, u16 row, const char* expect) {
    ByteSlice want = slice_from_cstr(expect);
    for (u64 index = 0; index < want.len; index += 1U) {
        char one[2] = { static_cast(char, want.ptr[index]), 0 };
        if (!fx_cell_is(fx, row, u16_from_u64(index), one)) {
            return false;
        }
    }
    return true;
}

/**
 * search the rendered final row for an exact byte substring.
 *
 * @param fx rendered fixture whose status row is inspected
 * @param needle null-terminated substring to find
 * @return true when all needle bytes occur contiguously in the row
 */
static inline bool fx_status_contains(const Fx* fx, const char* needle) {
    u8 row[512];
    u64 row_len = 0;
    u16 last = u16_from_u32(narrow_u32(fx->ws->view_dims.rows - 1U));
    for (u16 column = 0; column < fx->ws->view_dims.cols; column += 1U) {
        ByteSlice cell_bytes = cell_grid_cell_bytes(fx->grid, cell_grid_at(fx->grid, last, column));
        if (cell_bytes.len == 1 && row_len < sizeof(row)) {
            row[row_len] = cell_bytes.ptr[0];
            row_len += 1U;
        }
    }
    ByteSlice hay = slice_from_parts(row, row_len);
    ByteSlice want = slice_from_cstr(needle);
    for (u64 index = 0; index + want.len <= hay.len; index += 1U) {
        if (slice_eq(slice_sub(hay, index, index + want.len), want)) {
            return true;
        }
    }
    return false;
}

/**
 * compare a register value when the requested index is present.
 *
 * @param fx initialized fixture whose register bank is inspected
 * @param id register identity
 * @param index zero-based register value index
 * @param expect null-terminated expected value
 * @return true when the indexed value exactly matches expect
 */
static inline bool fx_reg_is(const Fx* fx, RegId id, u64 index, const char* expect) {
    if (index >= reg_count(&fx->ws->regs, id)) {
        return false;
    }
    return slice_eq(reg_value(&fx->ws->regs, id, index), slice_from_cstr(expect));
}

/**
 * resolve a register name and assert that it is valid.
 *
 * @param name single-byte register name
 * @return corresponding register identity
 */
static inline RegId fx_reg(char name) {
    RegId id = REG_DEFAULT;
    TEST_ASSERT(reg_from_char(static_cast(u32, name), &id));
    return id;
}

/**
 * compare the workspace message log with an expected string.
 *
 * @param fx initialized fixture whose message log is inspected
 * @param expect null-terminated expected message
 * @return true when the logged message exactly matches expect
 */
static inline bool fx_message_is(const Fx* fx, const char* expect) {
    return slice_eq(
        slice_from_parts(fx->ws->msg_log->message, fx->ws->msg_log->message_len),
        slice_from_cstr(expect)
    );
}
