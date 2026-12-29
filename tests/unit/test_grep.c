/*
 * author: Walter Linhares
 * created: 2026-12-28
 * modified: 2026-12-28
 */
#include "buffer/buffer.h"
#include "cmd_registry.h"
#include "core/allocator.h"
#include "core/arena.h"
#include "core/byte_buffer.h"
#include "core/fs.h"
#include "core/slice.h"
#include "core/types.h"
#include "editor.h"
#include "editor_test_util.h"
#include "fault_allocator.h"
#include "grep.h"
#include "picker.h"
#include "render.h"
#include "selection/selection.h"
#include "term/grid.h"
#include "term/input.h"
#include "test_harness.h"
#include "ui/theme.h"
#include "workspace_internal.h"

#include <stdio.h>
#include <string.h>

static constexpr u64 TEST_ARENA_CAP = 128ULL * 1024ULL;
static constexpr u64 UNLIMITED_BUDGET = UINT64_MAX;

/**
 * write raw bytes to path, aborting the test on any I/O failure.
 *
 * @param path nul-terminated filesystem path to create or truncate.
 * @param data raw byte pointer to write.
 * @param len byte count to write.
 */
static void write_raw_file(const char* path, const void* data, size_t len) {
    FILE* file = fopen(path, "wb");
    TEST_ASSERT(file != nullptr);
    if (len > 0U) {
        TEST_ASSERT(fwrite(data, 1U, len, file) == len);
    }
    TEST_ASSERT(fclose(file) == 0);
}

/**
 * write a nul-terminated C string to path.
 *
 * @param path nul-terminated filesystem path to create or truncate.
 * @param text nul-terminated string content.
 */
static void write_text_file(const char* path, const char* text) {
    write_raw_file(path, text, strlen(text));
}

/**
 * format dir/name into a caller-owned fixed path buffer.
 *
 * @param out destination buffer receiving the nul-terminated path.
 * @param cap byte capacity of out.
 * @param dir directory path buffer without trailing slash.
 * @param name relative filename.
 */
static void join_cpath(char* out, size_t cap, const ByteBuffer* dir, const char* name) {
    ByteSlice dir_slice = byte_buffer_slice(dir);
    u64 name_len = strlen(name);
    TEST_ASSERT(dir_slice.len + 1U + name_len + 1U <= cap);
    memcpy(out, dir_slice.ptr, dir_slice.len);
    out[dir_slice.len] = '/';
    memcpy(out + dir_slice.len + 1U, name, name_len);
    out[dir_slice.len + 1U + name_len] = '\0';
}

/**
 * return true when haystack contains the literal substring needle.
 *
 * @param haystack byte slice to search.
 * @param needle nul-terminated substring.
 * @return true when needle appears inside haystack.
 */
static bool slice_has(ByteSlice haystack, const char* needle) {
    ByteSlice sub = slice_from_cstr(needle);
    if (sub.len == 0U) {
        return true;
    }
    if (sub.len > haystack.len) {
        return false;
    }
    u64 last = haystack.len - sub.len;
    for (u64 index = 0U; index <= last; index += 1U) {
        if (memcmp(haystack.ptr + index, sub.ptr, sub.len) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct {
    u16 row;
    u16 from_col;
    u16 to_col;
} GridRowSpan;

/**
 * check whether any cell inside span matches the vertical box-drawing divider glyph.
 *
 * @param grid rendered cell grid.
 * @param span target row and half-open column range.
 * @return true when a vertical separator glyph is found inside the column range.
 */
static bool row_has_vbar(const CellGrid* grid, GridRowSpan span) {
    const u8 vbar[3] = { 0xE2U, 0x94U, 0x82U };
    ByteSlice want = slice_from_parts(vbar, sizeof(vbar));
    for (u16 col = span.from_col; col < span.to_col; col += 1U) {
        ByteSlice got = cell_grid_cell_bytes(grid, cell_grid_at(grid, span.row, col));
        if (slice_eq(got, want)) {
            return true;
        }
    }
    return false;
}

/**
 * check whether the rendered characters inside span contain needle.
 *
 * @param grid rendered cell grid.
 * @param span target row and half-open column range.
 * @param needle nul-terminated ASCII substring to locate.
 * @return true when needle appears in the extracted row text.
 */
static bool row_span_has(const CellGrid* grid, GridRowSpan span, const char* needle) {
    u8 text[256];
    u64 len = 0U;
    for (u16 col = span.from_col; col < span.to_col && len < sizeof(text); col += 1U) {
        ByteSlice bytes = cell_grid_cell_bytes(grid, cell_grid_at(grid, span.row, col));
        if (bytes.len == 1U) {
            text[len] = bytes.ptr[0];
            len += 1U;
        } else if (bytes.len == 0U) {
            text[len] = ' ';
            len += 1U;
        }
    }
    return slice_has(slice_from_parts(text, len), needle);
}

/**
 * run grep_step until the active grep scan completes.
 *
 * @param ws workspace owning the active grep job.
 */
static void drain_grep(Workspace* ws) {
    u32 guard = 0U;
    while (grep_is_active(ws)) {
        TEST_ASSERT(grep_step(ws, fs_monotonic_ns(), UNLIMITED_BUDGET) == STATUS_OK);
        guard += 1U;
        TEST_ASSERT(guard < 1000U);
    }
}

/**
 * populate a temporary directory with source, ignored, and binary fixture files.
 *
 * @param scratch arena used for temp directory creation.
 * @param allocator allocator owning the returned directory path buffer.
 * @return directory path buffer owned by caller.
 */
static ByteBuffer* make_fixture_dir(Arena* scratch, Allocator allocator) {
    ByteBuffer* dir = nullptr;
    TEST_ASSERT(byte_buffer_create(allocator, 0U, &dir) == STATUS_OK);
    TEST_ASSERT(fs_temp_dir(scratch, dir) == STATUS_OK);

    char path[512];
    join_cpath(path, sizeof(path), dir, ".gitignore");
    write_text_file(path, "ignored.c\n");

    join_cpath(path, sizeof(path), dir, "alpha.c");
    write_text_file(path, "int main(void) {\n    return needle_one();\n}\n");

    join_cpath(path, sizeof(path), dir, "beta.c");
    write_text_file(path, "void helper(void) {\n  int value = 42;\n    needle_two();\n}\n");

    join_cpath(path, sizeof(path), dir, "ignored.c");
    write_text_file(path, "int ignored = needle_secret();\n");

    join_cpath(path, sizeof(path), dir, "blob.bin");
    const u8 bin_bytes[] = { 'n', 'e', 'e', 'd', 'l', 'e', '_', 'b', 'i', 'n', 0U, 'x' };
    write_raw_file(path, bin_bytes, sizeof(bin_bytes));
    return dir;
}

/**
 * remove fixture files and the temporary directory.
 *
 * @param scratch arena used for unlink calls.
 * @param dir fixture directory path buffer.
 */
static void cleanup_fixture_dir(Arena* scratch, ByteBuffer* dir) {
    const char* names[] = { ".gitignore", "alpha.c", "beta.c", "ignored.c", "blob.bin" };
    char path[512];
    for (u64 index = 0U; index < sizeof(names) / sizeof(names[0]); index += 1U) {
        join_cpath(path, sizeof(path), dir, names[index]);
        static_cast(void, fs_unlink(scratch, slice_from_cstr(path)));
    }
    static_cast(void, fs_remove_dir(scratch, byte_buffer_slice(dir)));
    byte_buffer_destroy(dir);
}

/**
 * find the index of the first grep match whose label contains needle, or UINT32_MAX.
 *
 * @param picker picker state to search.
 * @param needle nul-terminated substring to locate.
 * @return zero-based match index, or UINT32_MAX when absent.
 */
static u32 find_match_containing(const PickerState* picker, const char* needle) {
    u32 count = picker_match_count(picker);
    for (u32 index = 0U; index < count; index += 1U) {
        const PickerItem* item = picker_item_at(picker, picker_match_at(picker, index)->item_idx);
        if (slice_has(picker_item_label(picker, item), needle)) {
            return index;
        }
    }
    return UINT32_MAX;
}

/**
 * verify multi-file regex grep, exact line/col, trimmed snippet, .gitignore, and binary skipping.
 */
static void test_grep_filters_and_locations(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = make_fixture_dir(scratch, alloc);

    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 100U };
    TEST_ASSERT(ws_create(alloc, scratch, open, &ws) == STATUS_OK);
    TEST_ASSERT(cmd_reg_find(ws_commands(ws), SLICE_LIT("grep")) != nullptr);

    TEST_ASSERT(
        grep_open(ws, scratch, SLICE_LIT("needle_[a-z]+"), byte_buffer_slice(dir)) == STATUS_OK
    );
    drain_grep(ws);

    TEST_ASSERT(ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(ws->picker.kind == PICKER_GREP);
    TEST_ASSERT(picker_match_count(&ws->picker) == 2U);
    TEST_ASSERT(find_match_containing(&ws->picker, "needle_secret") == UINT32_MAX);
    TEST_ASSERT(find_match_containing(&ws->picker, "needle_bin") == UINT32_MAX);

    u32 alpha_idx = find_match_containing(&ws->picker, "alpha.c:2:12: return needle_one();");
    TEST_ASSERT(alpha_idx != UINT32_MAX);
    u32 beta_idx = find_match_containing(&ws->picker, "beta.c:3:5: needle_two();");
    TEST_ASSERT(beta_idx != UINT32_MAX);

    const PickerItem* alpha_item =
        picker_item_at(&ws->picker, picker_match_at(&ws->picker, alpha_idx)->item_idx);
    TEST_ASSERT(alpha_item->line == 2U);
    TEST_ASSERT(alpha_item->col == 12U);

    TEST_ASSERT(picker_click(ws, scratch, beta_idx, true) == STATUS_OK);
    TEST_ASSERT(ws->modal.mode == MODE_NORMAL);
    const Buffer* opened = ws_focused_buffer_const(ws)->buf;
    TEST_ASSERT(slice_has(buffer_file_path(opened), "beta.c"));
    u64 cursor_byte = sel_set_primary(ws_focused_view_const(ws)->sel).head;
    u64 line = 0U;
    u64 line_start = 0U;
    TEST_ASSERT(buffer_line_at(opened, cursor_byte, &line, &line_start) == STATUS_OK);
    TEST_ASSERT(line + 1U == 3U);
    TEST_ASSERT(cursor_byte - line_start + 1U == 5U);

    ws_destroy(ws);
    cleanup_fixture_dir(scratch, dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify invalid regex patterns report an error cleanly without crashing or leaking.
 */
static void test_grep_invalid_regex(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = make_fixture_dir(scratch, alloc);

    Workspace* ws = nullptr;
    WsOpenSpec open = { .rows = 24U, .cols = 80U };
    TEST_ASSERT(ws_create(alloc, scratch, open, &ws) == STATUS_OK);

    ExecStatus st = grep_open(ws, scratch, SLICE_LIT("[unclosed"), byte_buffer_slice(dir));
    TEST_ASSERT(st == STATUS_ERR_INVALID);
    TEST_ASSERT(ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!grep_is_active(ws));
    ByteSlice msg = slice_from_parts(ws->msg_log->message, ws->msg_log->message_len);
    TEST_ASSERT(slice_has(msg, "grep:"));

    TEST_ASSERT(grep_open(ws, scratch, slice_empty(), byte_buffer_slice(dir)) == STATUS_OK);
    TEST_ASSERT(ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(ws->picker.kind == PICKER_GREP);
    TEST_ASSERT(grep_restart_query(ws, scratch, SLICE_LIT("(bad")) == STATUS_OK);
    TEST_ASSERT(ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(picker_match_count(&ws->picker) == 0U);
    msg = slice_from_parts(ws->msg_log->message, ws->msg_log->message_len);
    TEST_ASSERT(slice_has(msg, "grep:"));

    picker_close(ws);
    TEST_ASSERT(!grep_is_active(ws));
    ws_destroy(ws);
    cleanup_fixture_dir(scratch, dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify wide picker renders a split syntax-highlighted preview pane and narrow picker stays
 * single-column.
 */
static void test_picker_preview_wide_and_narrow(void) {
    FaultAllocator fault;
    fault_allocator_init(&fault, nullptr);
    Arena* scratch = nullptr;
    TEST_ASSERT(arena_create(TEST_ARENA_CAP, &scratch) == STATUS_OK);
    Allocator alloc = fault_allocator_iface(&fault);
    ByteBuffer* dir = make_fixture_dir(scratch, alloc);

    Workspace* ws = nullptr;
    WsOpenSpec wide = { .rows = 24U, .cols = 100U };
    TEST_ASSERT(ws_create(alloc, scratch, wide, &ws) == STATUS_OK);
    TEST_ASSERT(
        grep_open(ws, scratch, SLICE_LIT("needle_one"), byte_buffer_slice(dir)) == STATUS_OK
    );
    drain_grep(ws);
    TEST_ASSERT(picker_match_count(&ws->picker) == 1U);

    CellGrid* wide_grid = nullptr;
    TEST_ASSERT(cell_grid_create(alloc, 24U, 100U, &wide_grid) == STATUS_OK);
    RenderCursor cursor = { 0 };
    TEST_ASSERT(render_workspace(ws, wide_grid, scratch, &cursor) == STATUS_OK);

    bool saw_sep = false;
    bool saw_header = false;
    bool saw_code = false;
    bool saw_highlight = false;
    CellColor cur_bg = theme_role_color(ws->theme, THEME_ROLE_CURSORLINE_BG);
    if (color_is_default(cur_bg)) {
        cur_bg = theme_role_color(ws->theme, THEME_ROLE_PICKER_SEL_BG);
    }
    for (u16 row = 5U; row < 20U; row += 1U) {
        GridRowSpan sep_span = { .row = row, .from_col = 45U, .to_col = 55U };
        GridRowSpan preview_span = { .row = row, .from_col = 50U, .to_col = 90U };
        if (row_has_vbar(wide_grid, sep_span)) {
            saw_sep = true;
        }
        if (row_span_has(wide_grid, preview_span, "alpha.c:2")) {
            saw_header = true;
        }
        if (row_span_has(wide_grid, preview_span, "return needle_one();")) {
            saw_code = true;
            const Cell* cell = cell_grid_at(wide_grid, row, 55U);
            if (color_eq(cell->bg, cur_bg)) {
                saw_highlight = true;
            }
        }
    }
    TEST_ASSERT(saw_sep);
    TEST_ASSERT(saw_header);
    TEST_ASSERT(saw_code);
    TEST_ASSERT(saw_highlight);
    cell_grid_destroy(wide_grid);

    ws_resize(ws, 24U, 60U);
    CellGrid* narrow_grid = nullptr;
    TEST_ASSERT(cell_grid_create(alloc, 24U, 60U, &narrow_grid) == STATUS_OK);
    TEST_ASSERT(render_workspace(ws, narrow_grid, scratch, &cursor) == STATUS_OK);
    bool narrow_split = false;
    for (u16 row = 5U; row < 20U; row += 1U) {
        GridRowSpan sep_span = { .row = row, .from_col = 25U, .to_col = 35U };
        if (row_has_vbar(narrow_grid, sep_span)) {
            narrow_split = true;
        }
    }
    TEST_ASSERT(!narrow_split);
    cell_grid_destroy(narrow_grid);

    picker_close(ws);
    TEST_ASSERT(ws->picker.preview == nullptr);
    ws_destroy(ws);
    cleanup_fixture_dir(scratch, dir);
    arena_destroy(scratch);
    TEST_ASSERT(fault_allocator_is_clean(&fault));
}

/**
 * verify Space / opens the live grep picker and Escape cancels cleanly with zero leaks.
 */
static void test_space_slash_and_cancel(void) {
    Fx fx = { 0 };
    fx_init_sized(&fx, "hello world\n", 24U, 80U);
    fx_send(
        &fx, (InputEvent){ .kind = INPUT_EVENT_KEY,
                           .as.key = { .code = KEY_CODEPOINT, .codepoint = ' ' } }
    );
    fx_send(
        &fx, (InputEvent){ .kind = INPUT_EVENT_KEY,
                           .as.key = { .code = KEY_CODEPOINT, .codepoint = '/' } }
    );
    TEST_ASSERT(fx.ws->modal.mode == MODE_PICKER);
    TEST_ASSERT(fx.ws->picker.kind == PICKER_GREP);
    fx_send(&fx, (InputEvent){ .kind = INPUT_EVENT_KEY, .as.key = { .code = KEY_ESC } });
    TEST_ASSERT(fx.ws->modal.mode == MODE_NORMAL);
    TEST_ASSERT(!grep_is_active(fx.ws));
    fx_destroy(&fx);
}

int main(void) {
    test_grep_filters_and_locations();
    test_grep_invalid_regex();
    test_picker_preview_wide_and_narrow();
    test_space_slash_and_cancel();
    return 0;
}
